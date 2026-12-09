#!/bin/bash
# selftest-caps-check-test.sh -- proves the three outcomes of the
# units_grant_no_capabilities check in selftest-worktree-crossuid.sh:
#   1. readable units with a capability directive  -> the check fails
#   2. readable units without one                 -> the check passes
#   3. a unit that is missing, empty or unreadable -> the check fails
# Runs unprivileged, in a directory it removes afterwards. Prints total=.
set -u
here=$(cd "$(dirname "$0")" && pwd)
X=$(mktemp -d "${TMPDIR:-/dev/shm}/caps-check-XXXXXX") || exit 2
trap 'chmod -R u+rwX "$X" 2>/dev/null; rm -rf "$X"' EXIT
total=0; passed=0
check() { total=$((total + 1)); if [[ $2 == 0 ]]; then passed=$((passed + 1)); echo "PASS $1: $3"; else echo "FAIL $1: $3"; fi; }

# The function under test, taken from the selftest itself so the two cannot drift.
eval "$(sed -n '/^units_grant_no_capabilities() {/,/^}/p' "$here/selftest-worktree-crossuid.sh")"
[[ $(type -t units_grant_no_capabilities) == function ]] || { echo "cannot load units_grant_no_capabilities"; exit 2; }

printf 'User=%%i\nExecStart=/bin/true\n' >"$X/reap.service"
printf 'User=overlayfs-pipeline\nExecStart=/bin/true\n' >"$X/service.service"
out=$(units_grant_no_capabilities "$X/reap.service" "$X/service.service"); rc=$?
check clean_units_pass $rc "$out"

for directive in 'AmbientCapabilities=CAP_SETUID' 'CapabilityBoundingSet=CAP_SYS_ADMIN' 'SecureBits=1' 'User=root'; do
    printf 'User=%%i\n%s\n' "$directive" >"$X/bad.service"
    out=$(units_grant_no_capabilities "$X/bad.service" "$X/service.service"); rc=$?
    [[ $rc != 0 ]] && rc=0 || rc=1
    check "directive_fails_${directive%%=*}" $rc "$out"
done

out=$(units_grant_no_capabilities "$X/missing.service" "$X/service.service"); rc=$?
[[ $rc != 0 ]] && rc=0 || rc=1
check missing_unit_fails $rc "$out"

: >"$X/empty.service"
out=$(units_grant_no_capabilities "$X/empty.service" "$X/service.service"); rc=$?
[[ $rc != 0 ]] && rc=0 || rc=1
check empty_unit_fails $rc "$out"

if [[ $(id -u) != 0 ]]; then
    printf 'User=%%i\n' >"$X/unreadable.service"; chmod 000 "$X/unreadable.service"
    out=$(units_grant_no_capabilities "$X/unreadable.service" "$X/service.service"); rc=$?
    [[ $rc != 0 ]] && rc=0 || rc=1
    check unreadable_unit_fails $rc "$out"
fi

echo "total=$total passed=$passed failed=$((total - passed))"
(( passed == total ))
