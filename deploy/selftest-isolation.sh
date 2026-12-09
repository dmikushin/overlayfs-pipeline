#!/usr/bin/env bash
# selftest-isolation.sh [--keep] [--negative] -- prove with a real, disposable
# system user that the pipeline's protections are kernel permissions.
#
# Installs this repository's HEAD as a release under /opt/NAME, provisions
# NAME=overlayfs-pipeline-selftest with deploy/provision.sh (user, group,
# dirs, quota, unit) and brings a fixture project up as the client (`up`), then
# checks, as the client user (the caller, made a member of the group):
#   store_rm        rm -rf of the snapshot store fails with EACCES
#   warm_write      writing into the warm tree fails with EACCES
#   canonical_write writing the canonical repository fails with EACCES
#   private_write   writing the service's private state/config fails with EACCES
#   build_hidden    a build command sees an empty backend and state, and cannot write the canonical repo
#   land            a landing through the socket publishes on the canonical repo's line and prints its OID
#   hangup          SIGKILL of the client kills the build; its active snapshot is removed
#   allowlist       the daemon refuses serve, init and remove -apply
#   quota           the service has its own /dev/shm quota and admission reads it
#   service_config  the service user cannot replace its config (rename over it)
#   release         every release file is root's and matches SHA256SUMS
#   install_env     no deployment step run as root uses the caller's PATH, and the root build ignores the caller's Go module cache
#   worktree_layers provision.sh -L under a root-owned parent: 2750 service:group, in the config, recreated by the unit
#   quota_config    quota_bytes in the config (added to an older one by provision.sh), re-applied by the unit at start
#   memory_limits   the unit renders MemoryMax (90 % of MemTotal) and the running daemon's leaf cgroup
#                   <service>/daemon has memory.max = service_memory_max_bytes (16 GiB) and no memory.high
# --negative afterwards grants the client ACL access to the store, warm tree,
# canonical repo and private dir, and requires the permission checks to FAIL.
# Everything is removed at exit unless --keep.
set -euo pipefail

# SELFTEST_NAME: another disposable name (a run whose files a hung
# filesystem holds cannot be reused); it must start with the default.
name=${SELFTEST_NAME:-overlayfs-pipeline-selftest}
[[ $name == overlayfs-pipeline-selftest* && $name =~ ^[a-z0-9-]+$ ]] || { echo "SELFTEST_NAME must start with overlayfs-pipeline-selftest" >&2; exit 2; }
client=$(id -un)
keep="" negative=""
for arg; do
    case $arg in
        --keep) keep=1 ;;
        --negative) negative=1 ;;
        *) echo "usage: $0 [--keep] [--negative]" >&2; exit 2 ;;
    esac
done
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/.." && pwd)
# The scratch root is the user's (this script is not run under sudo):
# $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch, as the Python harness does.
CHECKOUT=$src
. "$src/tests/scratch_root.sh"
work=${SELFTEST_WORK:-$SCRATCH_ROOT/service/selftest}
# A store root other than the default, as provision.sh -s gives it.
# SELFTEST_STOREROOT: another one, e.g. on a tmpfs of the selftest's own
# mounted with usrquota, so that no quota on /dev/shm itself is touched.
prefix=/opt/$name home=/var/lib/$name storeroot=${SELFTEST_STOREROOT:-/dev/shm/$name-store} store=$storeroot/$name
ctl=/run/$name/control.sock
canonical=$home/projects/p.git warm=$store/warm-p
# Every privileged step runs as root with an empty environment and the
# system's PATH only: sudo here keeps the caller's PATH, so a relative tool
# name would resolve through directories the caller can write.
S=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin HOME=/root)
as_user() { local user=$1; shift; /usr/bin/sudo -n -u "$user" /usr/bin/env -i PATH=/usr/bin:/bin "$@"; }
bs=$prefix/current/build-snapshotter

say() { printf 'selftest: %s\n' "$*" >&2; }
total=0 passed=0 failed=()
record() { # NAME STATUS DETAIL
    total=$((total + 1))
    if [[ $2 == 0 ]]; then passed=$((passed + 1)); printf 'PASS %s: %s\n' "$1" "$3"
    else failed+=("$1"); printf 'FAIL %s: %s\n' "$1" "$3"; fi
}

cleanup() {
    [[ -z $keep ]] || { say "kept $name (--keep)"; return; }
    "${S[@]}" systemctl disable --now "$name.service" >/dev/null 2>&1 || true
    "${S[@]}" rm -f "/etc/systemd/system/$name.service"
    # provision.sh's reaper units: left behind they take precedence over the
    # cross-uid selftest's copies in /run (same name, prefix /opt/$name).
    "${S[@]}" systemctl disable --now "$name-reap@$client.timer" >/dev/null 2>&1 || true
    "${S[@]}" rm -f "/etc/systemd/system/$name-reap@.service" "/etc/systemd/system/$name-reap@.timer"
    "${S[@]}" systemctl daemon-reload
    if id -u "$name" >/dev/null 2>&1; then
        "${S[@]}" setquota -u "$name" 0 0 0 0 "$("${S[@]}" findmnt -n -o TARGET --target "$(dirname "$storeroot")")" || true
        "${S[@]}" userdel "$name"
    fi
    ! getent group "$name" >/dev/null || "${S[@]}" groupdel "$name"
    "${S[@]}" rm -rf "$home" "$storeroot" "$prefix" "/run/$name" "/var/lib/$name-layers"
    rm -rf "$work"
}

# The client: the caller with its groups initialised again (so it has the new
# group), a fixed environment, and the daemon's control socket.
as_client() {
    /usr/bin/sudo -n -u "$client" -- /usr/bin/env PATH="$PATH" HOME="$HOME" BUILD_SNAPSHOTTER_CONTROL="$ctl" \
        GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t \
        GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t "$@"
}

# A permission check passes when the client's operation fails with EACCES.
denied() { # CHECK DESCRIPTION COMMAND...
    local check=$1 what=$2 out
    shift 2
    if out=$(as_client "$@" 2>&1); then
        record "$check" 1 "$what SUCCEEDED as $client"
        return
    fi
    if grep -q 'Permission denied' <<<"$out"; then
        record "$check" 0 "$what: $(head -1 <<<"$out")"
    else
        record "$check" 1 "$what failed, but not with EACCES: $out"
    fi
}

service_pids_matching() { # TEXT: pids of the service user whose cmdline contains TEXT
    local uid pid
    uid=$(id -u "$name")
    for pid in /proc/[0-9]*; do
        [[ $(stat -c %u "$pid" 2>/dev/null) == "$uid" ]] || continue
        tr '\0' ' ' <"$pid/cmdline" 2>/dev/null | grep -q -- "$1" && echo "${pid#/proc/}"
    done
    return 0
}

if id -u "$name" >/dev/null 2>&1 || [[ -e $prefix ]]; then
    say "removing leftovers of a previous run"
    keep_saved=$keep keep=""
    cleanup
    keep=$keep_saved
fi
trap cleanup EXIT
mkdir -p "$work"

# Root must never run a program found through the caller's PATH (S7, T1):
# every tool the deployment scripts run with sudo is planted first on PATH as
# a wrapper recording who ran it, and the caller's Go module cache is an
# empty directory. install.sh and provision.sh run with it.
plant=$work/plant
mkdir -p "$plant" "$work/empty-modcache"
for tool in env install tar sh bash mv ln chmod chown rm cp mkdir sha256sum git go groupadd useradd usermod \
            setquota systemctl tee test cmp sed id getent; do
    [[ -x /usr/bin/$tool ]] || continue
    printf '#!/bin/sh\necho "$(/usr/bin/id -u) %s" >> %s/planted.uids\nexec /usr/bin/%s "$@"\n' "$tool" "$work" "$tool" >"$plant/$tool"
    chmod +x "$plant/$tool"
done
planted() { PATH="$plant:$PATH" GOMODCACHE="$work/empty-modcache" "$@"; }
if planted "$src/install.sh" --activate "$prefix" >"$work/install.log" 2>&1; then
    install_ok=1
else
    install_ok=""
    # The plain retry installs the release the later checks need; its output
    # is kept, and without a release nothing below can run.
    "$src/install.sh" --activate "$prefix" 2>&1 | tee "$work/install-retry.log" >&2 ||
        { say "install.sh failed with and without planted tools ($work/install.log, $work/install-retry.log): no release to test"; exit 1; }
fi
layers_dir=/var/lib/$name-layers
planted "$here/provision.sh" -n "$name" -c "$client" -q 4194304 -w "$store" -L "$layers_dir" -s "$storeroot"

# Fixture project: two sources, a plain sh build (tools/build.sh: a source
# target is checked and copied to build/<source>.out; `all` builds both; `gate`
# blocks, as a shell whose command line carries the marker selftest-gate), its
# seed (build all) and verify (build the named targets) scripts.
fixture=$work/src
git init -q -b main "$fixture"
mkdir -p "$fixture/src" "$fixture/tools"
printf 'a1\n' >"$fixture/src/a.txt"
printf 'b1\n' >"$fixture/src/b.txt"
printf 'build/\n' >"$fixture/.gitignore"
cat >"$fixture/tools/build.sh" <<'BUILD'
#!/bin/sh
set -eu
for t in "$@"; do
    case $t in
    all) "$0" src/a.txt src/b.txt ;;
    src/*.txt) ! grep -q BROKEN "$t"; mkdir -p build/src; cp "$t" "build/$t.out" ;;
    gate) sh -c 'sleep 600; true selftest-gate' ;;
    *) echo "build: unknown target $t" >&2; exit 1 ;;
    esac
done
BUILD
cat >"$fixture/tools/pipeline-seed.sh" <<'SEED'
#!/bin/sh
set -eu
tools/build.sh all
SEED
cat >"$fixture/tools/pipeline-verify.sh" <<'VERIFY'
#!/bin/sh
set -eu
tools/build.sh "$@"
VERIFY
chmod +x "$fixture/tools/build.sh" "$fixture/tools/pipeline-seed.sh" "$fixture/tools/pipeline-verify.sh"
GIT_CONFIG_GLOBAL=/dev/null git -C "$fixture" add -A
GIT_CONFIG_GLOBAL=/dev/null git -C "$fixture" -c user.name=t -c user.email=t@t commit -qm base
cat >"$work/p.yml" <<YML
version: 1
project: p
landing:
  path: $warm
  seed: tools/pipeline-seed.sh
  verify: tools/pipeline-verify.sh
YML
# The daemon opens its socket before its first start attempt has succeeded
# (gated start: requests get "starting" until then): wait until status answers.
for _ in $(seq 1 100); do "${S[@]}" test -S "$ctl" && as_client "$bs" status >/dev/null 2>&1 && break; sleep 0.1; done
as_client "$bs" up -f "$work/p.yml" --source "$fixture"
say "project p is up"

root_ran=$(awk '$1 == 0 {print $2}' "$work/planted.uids" 2>/dev/null | sort -u | tr '\n' ' ' || true)
if [[ -n $install_ok && -z $root_ran ]]; then
    record install_env 0 "install and provision as root ran no tool from the caller's PATH; the build ignored the caller's module cache"
else
    record install_env 1 "root ran planted tools: '${root_ran}'; install without the caller's module cache ok=${install_ok:-no}: $(tail -2 "$work/install.log")"
fi

# --- worktree layers provisioned (-L under a root-owned parent) ----------------
wl_mode=$("${S[@]}" stat -c '%a %U:%G' "$layers_dir" 2>&1)
wl_cfg=$("${S[@]}" cat "$home/config.json" | grep -c "\"worktree_layers\": *\"$layers_dir\"")
wl_unit=$("${S[@]}" grep -c "install -d -m 2750 -o $name -g $name $layers_dir" "/etc/systemd/system/$name.service")
if [[ $wl_mode == "2750 $name:$name" && $wl_cfg == 1 && $wl_unit == 1 ]]; then
    record worktree_layers 0 "$layers_dir is 2750 $name:$name, named in the config, recreated by the unit"
else
    record worktree_layers 1 "$layers_dir: '$wl_mode', in config: $wl_cfg, unit ExecStartPre: $wl_unit"
fi

# --- permission checks -------------------------------------------------------
permission_checks() {
    denied store_rm "rm -rf $store/backend/snapshots" rm -rf "$store/backend/snapshots"
    "${S[@]}" test -d "$store/backend/snapshots" || record store_rm_intact 1 "snapshots directory is gone"
    denied warm_write "touch $warm/x" touch "$warm/x"
    denied canonical_write "touch $canonical/refs/heads/x" touch "$canonical/refs/heads/x"
    denied private_write "touch $home/private/x" touch "$home/private/x"
}
permission_checks

# --- the build cannot see the store --------------------------------------------
out=$work/out
as_client "$bs" exec -project p -o "$out" -- sh -c "
    ls -A $store/backend > \"\$OVERLAY_LAND_OUT/backend\"
    ls -A $home/private/state > \"\$OVERLAY_LAND_OUT/state\"
    if touch $canonical/refs/heads/x 2>/dev/null; then echo writable; else echo denied; fi > \"\$OVERLAY_LAND_OUT/canonical\"
    if touch $home/config.json 2>/dev/null; then echo writable; else echo denied; fi > \"\$OVERLAY_LAND_OUT/config\"
    id -u > \"\$OVERLAY_LAND_OUT/uid\"" 2>"$work/exec.err"
if [[ ! -s $out/backend && ! -s $out/state && $(cat "$out/canonical") == denied && $(cat "$out/config") == denied && -e $out/uid ]]; then
    record build_hidden 0 "build saw backend='' state='' canonical=denied config=denied"
else
    record build_hidden 1 "build saw backend='$(tr '\n' ' ' <"$out/backend")' state='$(tr '\n' ' ' <"$out/state")' canonical=$(cat "$out/canonical" 2>/dev/null) config=$(cat "$out/config" 2>/dev/null)"
fi

# --- a landing through the socket ----------------------------------------------
user=$work/user
cgit() { as_client git -c safe.directory="$canonical" -C "$canonical" "$@"; }
as_client git -c safe.directory="$canonical" clone -q "$canonical" "$user"
as_client git -C "$user" worktree add -q -b w "$work/worker"
printf 'a2\n' >"$work/worker/src/a.txt"
as_client git -C "$work/worker" commit -qam good
base=$(cgit rev-parse refs/heads/published)
printed=$(cd "$work/worker" && as_client "$bs" land -project p HEAD src/a.txt 2>"$work/land.err") || true
published=$(cgit rev-parse refs/heads/published)
if [[ $published != "$base" && $(cgit rev-parse refs/heads/published^) == "$base" && $printed == "$published" ]]; then
    record land 0 "published line $base -> $published; land printed the published OID"
else
    record land 1 "published line $base -> $published, printed '$printed'; $(tail -3 "$work/land.err")"
fi

# --- the client's death kills its build ----------------------------------------
as_client git -C "$work/worker" reset -q --hard HEAD^
printf 'b2\n' >"$work/worker/src/b.txt"
as_client git -C "$work/worker" commit -qam slow
(cd "$work/worker" && as_client sh -c 'echo $$ > "$1"; exec "$2" land -project p HEAD gate' sh "$work/client.pid" "$bs") \
    >/dev/null 2>"$work/hangup.err" &
deadline=$((SECONDS + 60))
while [[ -z $(service_pids_matching selftest-gate) ]]; do
    if (( SECONDS >= deadline )); then
        record hangup 1 "the gate build did not start: $(tail -3 "$work/hangup.err")"
        kill -KILL "$(cat "$work/client.pid")" || true   # the client process started above
        break
    fi
    sleep 0.1
done
if [[ -n $(service_pids_matching selftest-gate) ]]; then
    active=$(as_client "$bs" list | awk '$1 ~ /^build-/ {print $1}')
    pid=$(cat "$work/client.pid")
    kill -KILL "$pid"   # the client process started above, owned by the caller
    deadline=$((SECONDS + 60))
    while [[ -n $(service_pids_matching selftest-gate) ]] || as_client "$bs" list | grep -q '^build-'; do
        (( SECONDS < deadline )) || break
        sleep 0.1
    done
    left=$(service_pids_matching selftest-gate | tr '\n' ' ')
    remaining=$(as_client "$bs" list | awk '$1 ~ /^build-/ {print $1}' | tr '\n' ' ')
    if [[ -n $active && -z $left && -z $remaining && $(cgit rev-parse refs/heads/published) == "$published" ]]; then
        record hangup 0 "client pid $pid killed: build processes gone, active snapshot $active removed, published line unchanged"
    else
        record hangup 1 "after killing client $pid: build pids '$left', active snapshots '$remaining' (was '$active')"
    fi
fi
wait || true

# --- allow-list ----------------------------------------------------------------
refusals=""
for argv in "serve" "init -config /x" "remove -apply git-x"; do
    # shellcheck disable=SC2086
    reply=$(as_client python3 "$here/control-request.py" "$ctl" $argv)
    grep -q '"exit":2' <<<"$reply" && grep -q 'not allowed' <<<"$reply" || refusals+="$argv -> $reply; "
done
if [[ -z $refusals ]]; then record allowlist 0 "serve, init, remove -apply refused with exit 2"; else record allowlist 1 "$refusals"; fi

# --- quota -----------------------------------------------------------------------
limit=$(as_client "$bs" status -json | python3 -c 'import json,sys; print(json.load(sys.stdin).get("quota_limit_bytes", ""))')
q=$("${S[@]}" quota -w -u "$name" 2>/dev/null | awk '$1 == "tmpfs" || $1 ~ /shm/ {print $4}' | head -1)
if [[ $q == 4194304 && $limit == $((4194304 * 1024)) ]]; then
    record quota 0 "service quota on /dev/shm: hard $q KiB; admission (status) reads quota_limit_bytes=$limit of the service user"
else
    record quota 1 "service quota on /dev/shm is '$q' KiB (expected 4194304); status quota_limit_bytes='$limit'"
fi

# --- memory_limits ----------------------------------------------------------------
unit_max=$("${S[@]}" systemctl show -p MemoryMax --value "$name.service")
want_max=$(( $(awk '$1 == "MemTotal:" {print $2}' /proc/meminfo) * 1024 / 10 * 9 ))
main_pid=$("${S[@]}" systemctl show -p MainPID --value "$name.service")
leaf=/sys/fs/cgroup$("${S[@]}" cut -d: -f3 "/proc/$main_pid/cgroup")
leaf_max=$("${S[@]}" cat "$leaf/memory.max") leaf_high=$("${S[@]}" cat "$leaf/memory.high")
status_max=$(as_client "$bs" status -json | python3 -c 'import json,sys; print(json.load(sys.stdin).get("memory_limit_bytes", ""))')
if [[ $unit_max == "$want_max" && ${leaf##*/} == daemon && $leaf_max == $((16 << 30)) && $leaf_high == max && $status_max == $((16 << 30)) ]]; then
    record memory_limits 0 "unit MemoryMax=$unit_max (90 % of MemTotal); daemon leaf $leaf memory.max=$leaf_max memory.high=$leaf_high; status memory_limit_bytes=$status_max"
else
    record memory_limits 1 "unit MemoryMax=$unit_max (want $want_max); leaf $leaf memory.max=$leaf_max memory.high=$leaf_high; status memory_limit_bytes=$status_max"
fi

# --- quota_config: configured quota kept in the config, re-applied (B9) -----------
home_config=/var/lib/$name/config.json
cq() { "${S[@]}" python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("quota_bytes", ""))' "$home_config"; }
qc1=$(cq)
# A config from before quota_bytes: provision.sh adds it, keeping the rest.
"${S[@]}" python3 -c 'import json,sys; p=sys.argv[1]; c=json.load(open(p)); c.pop("quota_bytes", None); json.dump(c, open(p, "w"))' "$home_config"
"$here/provision.sh" -n "$name" -c "$client" -q 4194304 -w "$store" -L "$layers_dir" -s "$storeroot" -N >"$work/reprovision.log" 2>&1
qc2=$(cq)
# A reboot of tmpfs drops the quota: the unit's start re-applies it.
"${S[@]}" setquota -u "$name" 0 0 0 0 "$("${S[@]}" findmnt -n -o TARGET --target "$storeroot")"
"${S[@]}" systemctl restart "$name.service"
# The socket opens before the daemon's start completes (it refuses with 75
# "starting" until then): wait until status answers.
for _ in $(seq 1 100); do "${S[@]}" test -S "$ctl" && as_client "$bs" status >/dev/null 2>&1 && break; sleep 0.1; done
limit2=$(as_client "$bs" status -json | python3 -c 'import json,sys; print(json.load(sys.stdin).get("quota_limit_bytes", ""))')
if [[ $qc1 == $((4194304 * 1024)) && $qc2 == "$qc1" && $limit2 == "$qc1" ]]; then
    record quota_config 0 "config quota_bytes=$qc1; restored by provision.sh into an older config; re-applied by the unit after a reset to 0 (status reads $limit2)"
else
    record quota_config 1 "config quota_bytes '$qc1', after provision.sh on a config without it '$qc2', status after a reset and restart '$limit2' ($(tail -2 "$work/reprovision.log"))"
fi

# --- the service cannot replace its config or project settings ----------------
config=$(systemctl show -p ExecStart --value "$name.service" | grep -o -- '-config [^ ;]*' | cut -d' ' -f2)
service_cannot_replace() { # CHECK FILE
    local out
    if out=$(as_user "$name" sh -c 'tmp=$(mktemp "$1/.probe.XXXXXX") && cp "$2" "$tmp" && mv -f "$tmp" "$2"' \
                probe "$home/private" "$2" 2>&1); then
        record "$1" 1 "the service user replaced $2"
    else
        record "$1" 0 "the service user cannot replace $2: $(tail -1 <<<"$out")"
    fi
    "${S[@]}" sh -c 'rm -f "$1"/.probe.*' clean "$home/private"
}
service_cannot_replace service_config "$config"
release=$(readlink -f "$prefix/current")
owners=$(stat -c %U "$release" "$release"/* | sort -u | tr '\n' ' ')
if [[ $owners == "root " ]] && (cd "$release" && sha256sum --quiet --strict -c SHA256SUMS); then
    record release 0 "$release: every file root's and matching SHA256SUMS"
else
    record release 1 "$release: owners '$owners' or SHA256SUMS mismatch"
fi

# --- negative controls for the permission checks ---------------------------------
if [[ -n $negative ]]; then
    say "negative control: granting $client ACL rwx on the store, warm tree, canonical repo and private dir"
    "${S[@]}" setfacl -R -m "u:$client:rwX" "$store" "$canonical" "$home/private"
    "${S[@]}" setfacl -m "u:$client:rX" "$home" "$home/projects"
    before_total=$total before_failed=${#failed[@]}
    permission_checks
    negfail=$(( ${#failed[@]} - before_failed ))
    printf 'NEGATIVE: %d of %d permission checks failed without the protection: %s\n' \
        "$negfail" "$((total - before_total))" "${failed[*]:before_failed}"
    total=$before_total
    failed=("${failed[@]:0:before_failed}")
    passed=$((total - ${#failed[@]}))
fi

printf 'total=%d passed=%d failed=%d%s\n' "$total" "$passed" "${#failed[@]}" "$(i=0; for f in "${failed[@]}"; do i=$((i+1)); printf ' fail%d=%s' $i "$f"; done)"
(( ${#failed[@]} == 0 ))
