#!/bin/bash
# selftest-fsread-dstate.sh BINARY WORKDIR -- a read-only command exits within
# about one bound while its filesystem is really hung (slice-hygiene3 review
# H1/H2/H9). The service state lives on a dm device that is suspended
# (`dmsetup suspend` freezes the filesystem: reads of uncached data and every
# open for writing sleep in D state until the resume). Needs sudo for the
# device only; every device and mount is named overlayfs-pipeline-selftest-*.
#
# Checks, all while the device is suspended (bound: request_timeout 2 s):
#   direct   `status` (with -config) exits in < 4 s, the state group is
#            "unknown (filesystem unresponsive ...)", and its fs-read helper
#            is seen in D state (so the hang is real);
#   daemon   3 `status` through the daemon each exit in < 4 s (the daemon
#            answers without the stuck request supervisor and frees the slot);
#            the later ones find the group's helper in flight and are refused
#            at once without a new helper;
#   commands head, list, ps, logs, config, explain through the daemon are
#            refused with 75 naming the command within their bound; the
#            second head is refused at once (its helper is in flight);
#   gate     `folder create --project q` through the daemon is refused with 75 by the
#            runtime gate within the bound (+ 0.5 s gate grace);
#   audit    (slice-auditbound) with the LOG filesystem frozen (a second dm
#            device under the log directory, state on $W): a request through
#            the daemon answers within about one bound while its audit write
#            hangs, and `status` shows audit_records_dropped >= 1 (the daemon
#            has a few records in flight at that point);
#   format   `status` with a FIFO at format_version (another state, no
#            device) exits 75 in < 4 s.
# BINARY must be a testhooks build: the hook FS_READ_WRITE_PROBE=state makes
# the state group's helper open a file for writing first, which on the frozen
# filesystem sleeps in mnt_want_write, a wait SIGKILL does not end (measured:
# a plain read sleeps killably in folio_wait_bit and dies on the kill). For the
# audit section, FS_READ_WRITE_PROBE=audit-append makes the audit-append
# helper open a file for writing in the log's directory first (same hang on
# the frozen log filesystem).
# Prints PASS/FAIL lines and `total= passed= failed=`; exit 1 on any failure.
set -u
BS=$(realpath "$1")
W=$2
F=$W/fmt
DEV=overlayfs-pipeline-selftest-hy3r-$$
MNT=$W/$DEV-mnt
IMG=$W/$DEV.img
LDEV=overlayfs-pipeline-selftest-ab-$$
LMNT=$W/$LDEV-mnt
LIMG=$W/$LDEV.img
BOUND=2
LIMIT_MS=3500 # bound + 0.2 s two polls of the stuck check + slack
passed=0 failed=0
check() { # NAME CONDITION-RESULT DETAIL
  if [ "$2" = 0 ]; then echo "PASS: $1: $3"; passed=$((passed+1)); else echo "FAIL: $1: $3"; failed=$((failed+1)); fi
}
ms() { echo $(( ($(date +%s%N) - $1) / 1000000 )); }
# bounded OUT ERR UNBLOCK -- BS status ...: run it, give it 10 s, and if it is
# still running then (a regression: the command hangs with the filesystem)
# run UNBLOCK (resume the device, feed the FIFO) so this test never hangs;
# sets rc (124 for a hang) and t (ms until it ended or was found hanging).
bounded() {
  local out=$1 err=$2 unblock=$3 T i P; shift 3
  T=$(date +%s%N)
  "$@" > "$out" 2> "$err" & P=$!
  for i in $(seq 100); do kill -0 $P 2>/dev/null || break; sleep 0.1; done
  t=$(ms $T)
  if kill -0 $P 2>/dev/null; then
    $unblock; wait $P; rc=124
  else
    wait $P; rc=$?
  fi
}
resume_dev() { sudo dmsetup resume $DEV; }
resume_ldev() { sudo dmsetup resume $LDEV; }
feed_fifo() { : > $F/state/format_version; }
cleanup() {
  sudo dmsetup resume $DEV 2>/dev/null
  sudo dmsetup resume $LDEV 2>/dev/null
  [ -n "${DP:-}" ] && kill $DP 2>/dev/null
  [ -n "${SP:-}" ] && kill $SP 2>/dev/null
  wait 2>/dev/null
  sudo umount $MNT 2>/dev/null
  sudo umount $LMNT 2>/dev/null
  # A process of another mount namespace that copied the mount keeps the
  # device open; it is named, not killed.
  for d in $DEV $LDEV; do
    if ! sudo dmsetup remove --retry $d 2>/dev/null; then
      for f in /proc/[0-9]*/mountinfo; do grep -q "$d" $f 2>/dev/null && echo "cleanup: $d still mounted in the namespace of pid ${f//[^0-9]/}"; done
    fi
  done
  for l in ${LOOP:-} ${LLOOP:-}; do [ -n "$l" ] && sudo losetup -d $l; done
}
trap cleanup EXIT
rm -rf "$W"; mkdir -p "$W" "$MNT"
truncate -s 64M $IMG
LOOP=$(sudo losetup -f --show $IMG)
echo "0 $(sudo blockdev --getsz $LOOP) linear $LOOP 0" | sudo dmsetup create $DEV
sudo mkfs.ext4 -q /dev/mapper/$DEV
sudo mount /dev/mapper/$DEV $MNT && sudo chown "$(id -u):$(id -g)" $MNT

# Drop the page cache of every file of DIR (no sudo: posix_fadvise DONTNEED),
# so a read of its data goes to the suspended device.
uncache() { find "$1" -type f -exec dd if={} iflag=nocache count=0 status=none \; ; }
helpers_in_d() { # count fs-read helpers with a thread in D state
  local n=0 p t
  for p in $(pgrep -u "$(id -u)" -x "$(basename "$BS" | cut -c1-15)"); do
    # A helper is marked in its environment; one killed while a thread is
    # stuck is a zombie leader (Zl) whose environ and cmdline are gone.
    if ! { tr '\0' '\n' < /proc/$p/environ; } 2>/dev/null | grep -qx 'BUILD_SNAPSHOTTER_FS_READ_HELPER=1'; then
      [ "$(awk '/^State/{print $2}' /proc/$p/status 2>/dev/null)" = Z ] || continue
    fi
    for t in /proc/$p/task/*; do
      if [ "$(awk '/^State/{print $2}' $t/status 2>/dev/null)" = D ]; then
        echo "pid $p task ${t##*/} D wchan=$(cat $t/wchan 2>/dev/null)" >> $W/helpers.txt
        n=$((n+1)); break
      fi
    done
  done
  echo $n
}

# --- direct, with a serve for the plugin socket
$BS init -config $W/c.json -root $W/root -socket $W/sock/s.sock -state $MNT/state -view $W/view \
  -request-timeout $BOUND -readonly-plugin-timeout 1 -projects $MNT/projects -user-quota off -control $W/ctl.sock \
  -read-only-clients 1 -max-clients-per-uid 64 >/dev/null
echo seed > $MNT/state/head
mkdir -p $MNT/projects && echo '{}' > $MNT/projects/q.json  # a record the gate's load reads
$BS serve -config $W/c.json 2>$W/serve.log & SP=$!
for i in $(seq 50); do [ -S $W/sock/s.sock ] && break; sleep 0.1; done
$BS status -config $W/c.json > $W/warm.out 2>&1; check warm $? "status before the suspend exit=$?"
sync; uncache $MNT/state
cat $MNT/state/format_version >/dev/null  # cached: the hang is in status's own groups
sudo dmsetup suspend $DEV
# H3: without the write hook, status takes no write access anywhere: every
# helper it kills sleeps killably and is gone 1 s later (an open for writing
# would sleep in mnt_want_write and stay).
bounded $W/ro.out $W/ro.err resume_dev $BS status -config $W/c.json
sleep 1; d=$(helpers_in_d)
check readonly $([ $rc = 0 ] && [ $d = 0 ] && grep -q '^head=unknown' $W/ro.out && echo 0 || echo 1) "status exited $rc after ${t} ms; helpers left in D: $d"
export BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE=state
bounded $W/direct.out $W/direct.err resume_dev $BS status -config $W/c.json
check direct-exit $([ $t -lt $LIMIT_MS ] && [ $rc = 0 ] && echo 0 || echo 1) "status exited $rc after ${t} ms with the device suspended (limit $LIMIT_MS)"
grep -q '^head=unknown (.*filesystem unresponsive: fs-read state' $W/direct.out
check direct-field $? "$(grep '^head=' $W/direct.out | cut -c1-150)"
sleep 1; d=$(helpers_in_d)
check direct-real-hang $([ $d -ge 1 ] && echo 0 || echo 1) "fs-read helpers still in D state 1 s after their SIGKILL: $d"
bounded $W/direct2.out $W/direct2.err resume_dev $BS status -config $W/c.json
grep -q '^head=unknown (.*earlier command has not returned' $W/direct2.out
check direct-one-in-flight $([ $? = 0 ] && [ $t -lt $LIMIT_MS ] && echo 0 || echo 1) "second status exited $rc after ${t} ms: $(grep '^head=' $W/direct2.out | cut -c1-140)"
sudo dmsetup resume $DEV
sleep 0.5
check direct-helpers-gone $([ "$(helpers_in_d)" = 0 ] && echo 0 || echo 1) "no fs-read helper left after the resume"
kill $SP; wait $SP 2>/dev/null; SP=

# --- through the daemon
# Every read-only command's helper opens a file for writing first (stuck
# where SIGKILL does not reach once the filesystem is frozen).
export BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE=state,cmd-head,cmd-list,cmd-ps,cmd-logs,cmd-config,cmd-explain
$BS daemon -config $W/c.json 2>$W/daemon.log & DP=$!
export BUILD_SNAPSHOTTER_CONTROL=$W/ctl.sock
# The daemon opens its control socket before its start has succeeded: until then every
# request answers 75 "starting since ..." (selftest-isolation.sh waits the same way). The
# sockets alone let the warm check run while the daemon was still starting: measured
# "daemon refused status (request 7a0b4a806e7e): ... starting since ...", and the check
# failed for that, so wait for an answer before checking one.
for i in $(seq 100); do [ -S $W/ctl.sock ] && [ -S $W/sock/s.sock ] && $BS status >/dev/null 2>&1 && break; sleep 0.1; done
$BS status > $W/dwarm.out 2>&1; check daemon-warm $? "status through the daemon before the suspend"
sync; uncache $MNT/state; uncache $MNT/projects
cat $MNT/state/format_version >/dev/null  # cached: the hang is in status's own groups
sudo dmsetup suspend $DEV
for n in 1 2 3; do
  bounded $W/daemon$n.out $W/daemon$n.err resume_dev $BS status
  check daemon-exit-$n $([ $t -lt $LIMIT_MS ] && echo 0 || echo 1) "status $n through the daemon exited $rc after ${t} ms (one read-only slot; limit $LIMIT_MS)"
done
grep -q '^head=unknown (.*earlier command has not returned' $W/daemon3.out
check daemon-one-in-flight $? "$(grep '^head=' $W/daemon3.out | cut -c1-160)"
d=$(helpers_in_d)
check daemon-helpers $([ $d = 1 ] && echo 0 || echo 1) "fs-read helpers in D state after 3 requests: $d (one: the state group's, in flight)"
# The other read-only commands, each through the daemon: refused with 75
# naming the command within its bound (list and ps: + the plugin deadline).
for c in head list ps logs config "explain 0123456789ab"; do
  name=${c%% *}
  lim=$LIMIT_MS; case $name in list|ps) lim=$((LIMIT_MS + 1000)) ;; esac
  bounded $W/cmd-$name.out $W/cmd-$name.err resume_dev $BS $c
  grep -q "filesystem unresponsive: $name (" $W/cmd-$name.err; found=$?
  check cmd-$name $([ $t -lt $lim ] && [ $rc = 75 ] && [ $found = 0 ] && echo 0 || echo 1) \
    "$c through the daemon exited $rc after ${t} ms (limit $lim): $(grep -o 'filesystem unresponsive.*' $W/cmd-$name.err | head -1 | cut -c1-110)"
done
bounded $W/cmd-head2.out $W/cmd-head2.err resume_dev $BS head
grep -q "earlier command has not returned" $W/cmd-head2.err; found=$?
check cmd-head-one-in-flight $([ $t -lt 1000 ] && [ $rc = 75 ] && [ $found = 0 ] && echo 0 || echo 1) "second head exited $rc after ${t} ms"
# The runtime gate (H6): a folder create of project q, whose record the gate cannot read.
bounded $W/gate.out $W/gate.err resume_dev $BS folder create --project q
grep -q "runtime gate of project q" $W/gate.err; found=$?
check gate $([ $t -lt $LIMIT_MS ] && [ $rc = 75 ] && [ $found = 0 ] && echo 0 || echo 1) "folder create --project q exited $rc after ${t} ms: $(grep -o 'runtime gate.*' $W/gate.err | head -1 | cut -c1-140)"
sudo dmsetup resume $DEV
unset BUILD_SNAPSHOTTER_CONTROL
# The audit section starts its own daemon in DP: stop this one first, or it
# outlives the run and cleanup's wait never returns (integrate-g10: two runs
# hung > 2 h after total=26, the first daemon alive).
kill $DP 2>/dev/null; wait $DP 2>/dev/null; DP=

# --- audit (slice-auditbound): the LOG filesystem frozen, the state healthy.
# The daemon logs to $LMNT/log/audit.jsonl on its own suspended dm device; its
# audit-append helper opens a file for writing there first (the write probe),
# which on the frozen filesystem sleeps where SIGKILL does not reach. A client
# request through this daemon must still answer within about one bound, and
# status must show the drop counter.
A=$W/audit
mkdir -p $A $LMNT
truncate -s 64M $LIMG
LLOOP=$(sudo losetup -f --show $LIMG)
echo "0 $(sudo blockdev --getsz $LLOOP) linear $LLOOP 0" | sudo dmsetup create $LDEV
sudo mkfs.ext4 -q /dev/mapper/$LDEV
sudo mount /dev/mapper/$LDEV $LMNT && sudo chown "$(id -u):$(id -g)" $LMNT
$BS init -config $A/c.json -root $A/root -socket $A/sock/s.sock -state $A/state -view $A/view \
  -request-timeout $BOUND -user-quota off -control $A/ctl.sock -log-file $LMNT/log/audit.jsonl >/dev/null
echo seed > $A/state/head
export BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE=audit-append
$BS daemon -config $A/c.json 2>$A/daemon.log & DP=$!
export BUILD_SNAPSHOTTER_CONTROL=$A/ctl.sock
for i in $(seq 100); do [ -S $A/ctl.sock ] && grep -q 'daemon listening' $A/daemon.log && break; sleep 0.1; done
$BS status > $A/warm.out 2>&1; check audit-warm $? "status through the audit daemon before the suspend exit=$?"
grep -q '^audit_records_dropped=0' $A/warm.out; check audit-counter-zero $? "status shows audit_records_dropped=0 before the suspend: $(grep '^audit_records_dropped' $A/warm.out)"
sync; uncache $LMNT; uncache $A
sudo dmsetup suspend $LDEV
bounded $A/req.out $A/req.err resume_ldev $BS head
check audit-request $([ $t -lt $LIMIT_MS ] && [ $rc = 0 ] && grep -q '^seed' $A/req.out && echo 0 || echo 1) \
  "head through the daemon with the log frozen exited $rc after ${t} ms (limit $LIMIT_MS): $(head -c 120 $A/req.err)"
# The first status can race the first bounded helper (still within its bound,
# its drop not yet counted); poll until the counter is non-zero (bounded run).
drops=0
for i in $(seq 30); do
  bounded $A/st.out $A/st.err resume_ldev $BS status
  drops=$(grep '^audit_records_dropped=' $A/st.out | cut -d= -f2)
  [ -n "$drops" ] && [ "$drops" -ge 1 ] && break
  sleep 0.2
done
check audit-drop-counted $([ -n "$drops" ] && [ "$drops" -ge 1 ] && echo 0 || echo 1) "status with the log frozen: audit_records_dropped=${drops:-none} (want >= 1), last exited $rc after ${t} ms"
sudo dmsetup resume $LDEV
unset BUILD_SNAPSHOTTER_CONTROL BUILD_SNAPSHOTTER_TEST_FS_READ_WRITE_PROBE
kill $DP 2>/dev/null; wait $DP 2>/dev/null; DP=

# --- format_version a FIFO (no device)
$BS init -config $F/c.json -root $F/root -socket $F/sock/s.sock -state $F/state -view $F/view -request-timeout $BOUND -user-quota off >/dev/null
rm -f $F/state/format_version; mkfifo $F/state/format_version
bounded $F/out $F/err feed_fifo $BS status -config $F/c.json
check format-exit $([ $t -lt $LIMIT_MS ] && [ $rc = 75 ] && echo 0 || echo 1) "status exited $rc after ${t} ms with format_version a FIFO: $(grep -o 'state_format_error=.*' $F/out | cut -c1-120)"

echo "total=$((passed+failed)) passed=$passed failed=$failed"
[ $failed = 0 ]
