#!/usr/bin/env bash
# notify-probe.sh RUNS [barrier|nobarrier] -- the main-pid handover probe on
# the system manager (review F5). Builds the probe (notify_probe_test.go),
# then RUNS times starts a disposable unit overlayfs-pipeline-rehearsal-probe
# (Type=simple, NotifyAccess=all) whose main process starts a child that
# announces MAINPID=<child> and then exits at once; records whether systemd
# kept the unit active with the child as main process, and stops the unit.
# Prints one line per run and a total. Needs sudo for systemd-run/systemctl
# on that unit name only.
set -euo pipefail
runs=${1:?usage: notify-probe.sh RUNS [barrier|nobarrier]}
mode=${2:-barrier}
here=$(cd "$(dirname "$0")/.." && pwd)
work=${NOTIFY_PROBE_WORK:-/dev/shm/notify-probe}
mkdir -p "$work"
chmod 0755 "$work"
(cd "$here" && GO111MODULE=on go test -c -o "$work/probe" ./cmd/build-snapshotter)
chmod 0755 "$work/probe"
unit=overlayfs-pipeline-rehearsal-probe
extra=()
[[ $mode == nobarrier ]] && extra=(-E NOTIFY_PROBE_NOBARRIER=1)
kept=0
for ((i = 1; i <= runs; i++)); do
    sudo -n systemctl reset-failed "$unit" 2>/dev/null || true
    rm -f "$work/child.pid"
    sudo -n systemd-run --quiet --unit="$unit" -p Type=simple -p NotifyAccess=all \
        -E NOTIFY_PROBE_ROLE=parent -E NOTIFY_PROBE_PIDFILE="$work/child.pid" "${extra[@]}" "$work/probe" -test.run '^TestNotifyProbe$'
    # The child writes its pid after notifying; the parent exits right after.
    for ((w = 0; w < 200; w++)); do [[ -s $work/child.pid ]] && break; sleep 0.01; done
    sleep 1
    child=$(cat "$work/child.pid" 2>/dev/null || echo none)
    state=$(systemctl show -p MainPID -p ActiveState -p SubState --value "$unit" | paste -sd' ')
    if [[ $state == "active running $child" ]]; then
        kept=$((kept + 1)); verdict=kept
    else
        verdict=lost
    fi
    printf 'run=%d mode=%s state="%s" verdict=%s\n' "$i" "$mode" "$state" "$verdict"
    sudo -n systemctl stop "$unit" 2>/dev/null || true
    sudo -n systemctl reset-failed "$unit" 2>/dev/null || true
done
printf 'mode=%s total=%d kept=%d lost=%d\n' "$mode" "$runs" "$kept" "$((runs - kept))"
