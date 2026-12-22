#!/usr/bin/env bash
# provision.sh [options] -- create (idempotently) the system user and group,
# directories, config, store quota and systemd unit of an overlayfs-pipeline
# service. Run as a user with sudo; every privileged step runs through
# /usr/bin/sudo -n /usr/bin/env -i PATH=/usr/sbin:/usr/bin:/bin (Debian keeps
# useradd and setquota in /usr/sbin; on Arch it is a link to /usr/bin).
#
#   -n NAME     user, group, unit and directory name (default overlayfs-pipeline)
#   -c USER     client user added to the group NAME (repeatable; default: none)
#   -q KIB      hard block quota of NAME on the store's filesystem in KiB (required)
#   -s STORE    directory under which the service's store (STORE/NAME) lives
#               (default /dev/shm; created root:root 0755 when missing)
#   -p PREFIX   release prefix with a `current` link (default /opt/NAME; see install.sh)
#   -w DIR      directory under which project files may put their path
#               (path:; repeatable; on an existing config it replaces project_paths);
#               the service creates its build paths there, so the service's user
#               must be able to create directories in it
#   -N          do not enable and start the unit
#
# Layout:
#   /var/lib/NAME            0750 root:NAME  home; group members traverse to projects
#   /var/lib/NAME/config.json 0640 root:NAME  the service reads it; neither it nor
#                                            anything running as it can change or replace it
#   /var/lib/NAME/private    0700 NAME:NAME  state/, run/plugin.sock
#   /var/lib/NAME/log        0750 NAME:NAME  audit.jsonl and requests/ (0640): the group
#                                            reads them (explain, logs, an operator)
#   /var/lib/NAME/projects   0750 NAME:NAME  <project>.git (the service writes, the group
#                                            reads), <project>.yml and <project>.state (`up`)
#   STORE/NAME               0700 NAME:NAME  backend/, view/, warm trees
#   /run/NAME/control.sock   0660 NAME:NAME  clients = members of group NAME
#   /run/NAME-folders/<id>   0700 NAME:NAME + ACL u:<agent>:x  agent folders (folder.go;
#                                            the unit creates /run/NAME-folders 0711)
#   /var/lib/systemd/linger/NAME             the user's manager lingers (folder units)
# A client's existing processes get the new group only with a new login
# session (or `sudo -u USER ...`, which initialises the groups again). The
# client's systemd user manager, which runs the containers' units, outlives
# logins: it gets the group when user@UID.service is started again.
set -euo pipefail

say() { printf 'provision: %s\n' "$*" >&2; }
name=overlayfs-pipeline prefix="" quota="" start=1 storeroot=/dev/shm
clients=() paths=()
while getopts n:c:q:p:w:s:N opt; do
    case $opt in
        n) name=$OPTARG ;;
        c) clients+=("$OPTARG") ;;
        q) quota=$OPTARG ;;
        p) prefix=$OPTARG ;;
        w) paths+=("$OPTARG") ;;
        s) storeroot=$OPTARG ;;
        N) start="" ;;
        *) say "usage: provision.sh [-n NAME] [-c USER]... -q KIB [-p PREFIX] [-w PATH]... [-s STORE] [-N]"; exit 2 ;;
    esac
done
[[ $name =~ ^[a-z][a-z0-9-]*$ ]] || { say "invalid name $name"; exit 2; }
[[ $quota =~ ^[1-9][0-9]*$ ]] || { say "-q KIB (hard block quota on the store's filesystem) is required"; exit 2; }
[[ $storeroot == /* ]] || { say "-s STORE must be an absolute path"; exit 2; }
prefix=${prefix:-/opt/$name}
home=/var/lib/$name
store=$storeroot/$name
bin=$prefix/current/workspaced
[[ -x $bin ]] || { say "$bin is missing: install a release first (install.sh --activate $prefix)"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
# Every privileged step runs as root with an empty environment and the
# system's PATH only: sudo here keeps the caller's PATH, so a relative tool
# name would resolve through directories the caller can write.
S=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/sbin:/usr/bin:/bin HOME=/root)
as_user() { local user=$1; shift; /usr/bin/sudo -n -u "$user" /usr/bin/env -i PATH=/usr/bin:/bin "$@"; }

# The filesystem that will hold the store (STORE itself may not exist yet:
# its nearest existing ancestor is on it).
existing=$storeroot
until "${S[@]}" test -e "$existing"; do existing=$(dirname -- "$existing"); done
quotafs=$("${S[@]}" findmnt -n -o TARGET --target "$existing")
# B9 precondition, checked before anything is created: without usrquota on
# that filesystem setquota fails and every build is refused with 75. The
# unit checks it again at every start (check-quota-mount).
mountopts=$("${S[@]}" findmnt -n -o OPTIONS --target "$quotafs")
if [[ ,$mountopts, != *,usrquota,* ]]; then
    read -r src fstype opts < <("${S[@]}" findmnt -n -o SOURCE,FSTYPE,OPTIONS --target "$quotafs")
    say "$quotafs is not mounted with usrquota: the service's quota cannot be applied and every build would be refused with 75"
    if [[ $fstype == tmpfs ]]; then
        # The kernel refuses "tmpfs: Cannot enable quota on remount".
        say "tmpfs cannot enable usrquota by a remount (the kernel refuses), so it must be among the options $quotafs is mounted with:"
        say "put this line in /etc/fstab (or the option in its mount unit's Options=); it takes effect at its next mount, for /dev/shm the next boot"
        say "(systemd itself mounts /dev/shm with usrquota when the kernel supports tmpfs quotas); then run provision.sh again:"
    else
        say "add this line to /etc/fstab, then remount $quotafs (mount -o remount $quotafs) and run provision.sh again:"
    fi
    printf '%s %s %s %s,usrquota 0 0\n' "$src" "$quotafs" "$fstype" "${opts#rw,}" >&2
    exit 1
fi

# The service mounts agent folders with allow_other (their users are not the
# service's), which fusermount3 refuses a non-root user without this line.
if ! "${S[@]}" grep -Eqs '^[[:space:]]*user_allow_other[[:space:]]*$' /etc/fuse.conf; then
    say "/etc/fuse.conf does not set user_allow_other: fusermount3 would refuse the service's folder mounts (option allow_other) and every \`workspace up\` would fail; add the line user_allow_other to it, then run provision.sh again"
    exit 1
fi

getent group "$name" >/dev/null || { "${S[@]}" groupadd --system "$name"; say "group $name created"; }
if ! id -u "$name" >/dev/null 2>&1; then
    "${S[@]}" useradd --system --gid "$name" --home-dir "$home" --no-create-home --shell /usr/sbin/nologin "$name"
    say "user $name created"
fi
# Agent folders run in units of the service user's own systemd user manager
# (folder.go): it must linger, or it stops (with every folder) when the
# user's last session ends, and never starts without one. Idempotent.
"${S[@]}" loginctl enable-linger "$name"
linger=$("${S[@]}" loginctl show-user "$name" -P Linger 2>/dev/null || true)
[[ $linger == yes ]] || { say "error: loginctl enable-linger $name did not take effect (Linger=${linger:-unknown}); folders need the user's manager"; exit 1; }
# The daemon reaches that manager through its user bus (hostCtl in folder.go:
# from a request's PID namespace the manager's private socket refuses it).
# Without a bus the unit starts and every `workspace up` fails.
uid=$(id -u "$name")
"${S[@]}" systemctl start "user@$uid.service"
"${S[@]}" test -S "/run/user/$uid/bus" || {
    say "error: the systemd user manager of $name (user@$uid.service) has no user bus /run/user/$uid/bus, so the service could mount no folder; install the bus's user units (Debian: the package dbus-user-session), run systemctl restart user@$uid.service, then provision.sh again"
    exit 1
}
for client in "${clients[@]}"; do
    if ! id -nG "$client" | tr ' ' '\n' | grep -qx "$name"; then
        "${S[@]}" usermod -aG "$name" "$client"
        say "$client added to group $name (new login sessions get it; its containers need systemctl restart user@$(id -u "$client").service too, which stops everything in that user manager)"
    fi
done

# Root owns the directory that holds the config, so the service cannot
# rename anything over it either; projects/ is the service's (`up` creates
# canonical repositories and stores project files there).
"${S[@]}" install -d -m 0750 -o root -g "$name" "$home"
"${S[@]}" test -d "$storeroot" || "${S[@]}" install -d -m 0755 -o root -g root "$storeroot"
"${S[@]}" install -d -m 0750 -o "$name" -g "$name" "$home/projects" "$home/log"
"${S[@]}" install -d -m 0700 -o "$name" -g "$name" "$home/private" "$store" "$store/view"
config=$home/config.json
config_before=$("${S[@]}" sha256sum "$config" 2>/dev/null || true)
if "${S[@]}" test -e "$config"; then
    # An existing config gets the configured quota (B9; configs from before
    # quota_bytes have none) and, when -w is given, its project_paths: the flag
    # used to reach only `init`, so a re-provision dropped it in silence and
    # `git create` then refused every path ("not under an allowed prefix
    # (config project_paths: )"). The operator's -w set replaces the old one.
    "${S[@]}" python3 -c 'import json, os, sys
p, q, paths = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
c = json.load(open(p))
changed = False
if c.get("quota_bytes") != q:
    c["quota_bytes"] = q
    changed = True
if paths and c.get("project_paths") != paths:
    c["project_paths"] = paths
    changed = True
if changed:
    t = p + ".new"
    with open(t, "w") as f:
        json.dump(c, f, indent=2); f.write("\n"); f.flush(); os.fsync(f.fileno())
    os.chmod(t, 0o640); os.rename(t, p)
    print("provision: quota_bytes=%d project_paths=%s set in %s" % (q, paths, p), file=sys.stderr)' "$config" $((quota * 1024)) "${paths[@]}"
fi
if ! "${S[@]}" test -e "$config"; then
    # init runs as the service user (it creates the private directories);
    # root then installs its config where only root can write.
    draft=$home/private/.config-draft.json
    init_paths=()
    for path in "${paths[@]}"; do init_paths+=(-project-path "$path"); done
    "${S[@]}" rm -f "$draft"
    as_user "$name" "$bin" init -config "$draft" -root "$store/backend" -socket "$home/private/run/plugin.sock" \
        -state "$home/private/state" -view "$store/view" -log-file "$home/log/audit.jsonl" \
        -projects "$home/projects" -control "/run/$name/control.sock" -user-quota required -quota-bytes $((quota * 1024)) "${init_paths[@]}" >/dev/null
    "${S[@]}" install -m 0640 -o root -g "$name" "$draft" "$config"
    "${S[@]}" rm -f "$draft"
    say "config $config created"
fi
# A config from before the group-readable audit log keeps it under private/
# (0700): log_file moves to $home/log, where the group reads it; the old path
# is kept as previous_log_file, whose history explain and logs still read
# (the old files are neither moved nor deleted).
"${S[@]}" python3 -c 'import json, os, sys
p, new = sys.argv[1], sys.argv[2]
c = json.load(open(p))
if c.get("log_file", "").startswith(os.path.dirname(os.path.dirname(new)) + "/private/"):
    c["previous_log_file"] = c["log_file"]
    c["log_file"] = new
    t = p + ".new"
    with open(t, "w") as f:
        json.dump(c, f, indent=2); f.write("\n"); f.flush(); os.fsync(f.fileno())
    os.chmod(t, 0o640); os.rename(t, p)
    print("provision: log_file=%s set in %s" % (new, p), file=sys.stderr)' "$config" "$home/log/audit.jsonl"
"${S[@]}" chown "root:$name" "$config"
"${S[@]}" chmod 0640 "$config"

# Own quota: admission (space.go) reads the service's quota, so agents'
# files cannot starve landings and landings cannot fill the agents' quota.
# The quota is set on the filesystem that holds the store (and again by the
# unit at every start: a tmpfs quota does not survive a reboot).
"${S[@]}" setquota -u "$name" 0 "$quota" 0 0 "$quotafs"
# Verify the quota is really in effect, not just that setquota exited 0.
# Two failure modes are caught here:
#  - no record at all: the user does not appear in repquota of the store's
#    filesystem (setquota failed silently, e.g. the fs lost usrquota);
#  - a record whose hard limit reads 0: on some filesystems (measured on
#    tmpfs) `setquota -u U 0 HARD 0 0 FS` exits 0 but leaves hard=0, and
#    writes past HARD are NOT refused with EDQUOT.
# Read the record back on the store's own filesystem: repquota names the
# user and the mount explicitly (quota(1) prints only filesystem types, and
# a user can hold records on several filesystems of one type, e.g. /dev/shm
# and a private tmpfs).
quota_hard=$("${S[@]}" repquota -u "$quotafs" 2>/dev/null | awk -v u="$name" '$1 == u { print $5 }' | head -1)
if [[ -z $quota_hard || $quota_hard != "$quota" ]]; then
    say "setquota reported success but user $name has no hard block quota of $quota KiB on $quotafs (repquota shows hard limit ${quota_hard:-none}); the service's quota is not in effect and every build would be refused with 75"
    "${S[@]}" quota -v -u "$name" >&2 || true
    exit 1
fi
say "quota of $name on $quotafs verified: hard block limit $quota KiB"

unit=/etc/systemd/system/$name.service
# The unit's MemoryMax: a host backstop at 90 % of MemTotal (the daemon
# caps its own leaf at service_memory_max_bytes, and each job itself).
memory_max=$(( $(awk '$1 == "MemTotal:" {print $2}' /proc/meminfo) * 1024 / 10 * 9 ))
rendered=$(sed -e "s|@NAME@|$name|g" -e "s|@PREFIX@|$prefix|g" -e "s|@HOME@|$home|g" -e "s|@STORE@|$store|g" -e "s|@QUOTA_KIB@|$quota|g" -e "s|@QUOTAFS@|$quotafs|g" -e "s|@MEMORY_MAX@|$memory_max|g" "$here/overlayfs-pipeline.service")
if [[ $("${S[@]}" cat "$unit" 2>/dev/null || true) != "$rendered" ]]; then
    printf '%s\n' "$rendered" | "${S[@]}" tee "$unit" >/dev/null
    "${S[@]}" systemctl daemon-reload
    say "unit $unit written"
fi
if [[ -n $start ]]; then
    # A running daemon read the config at its start, while each request's
    # process reads the file: until a restart the two disagree (the daemon
    # skipped projects under a new project_paths). A reload is no way out: the
    # handover does nothing when the daemon already runs `current`. The restart
    # cuts requests in flight, so it is the operator's.
    if [[ -n $config_before && $config_before != "$("${S[@]}" sha256sum "$config")" ]] &&
        "${S[@]}" systemctl is-active --quiet "$name.service"; then
        say "$config changed, and the running daemon still uses the old one: run systemctl restart $name.service (it cuts requests in flight)"
    fi
    "${S[@]}" systemctl enable --now "$name.service" >/dev/null 2>&1 || { "${S[@]}" systemctl status --no-pager "$name.service" >&2 || true; say "systemctl enable --now $name.service failed (status above)"; exit 1; }
    # The unit's ExecStartPost waits for the control socket; it is checked
    # here too (with Type=simple alone a client 8 ms early found no socket).
    # Wait for the control socket, but also watch the unit's own state: with
    # StartLimitIntervalSec=0 a failing unit stays "activating" and restarts
    # forever, so the socket wait alone would burn its full 30 s. A unit that
    # has already failed a start attempt (Result != success while activating)
    # will not listen; fail fast with its status.
    # Wait for the control socket, but bound the wait by the unit's own start
    # attempts: with StartLimitIntervalSec=0 a failing unit stays
    # "activating" and restarts every RestartSec forever, so the socket wait
    # alone would burn its full 30 s. N consecutive observed failed attempts
    # (Result=exit-code while activating) mean the unit will not listen.
    fails=0
    for _ in $(seq 1 300); do
        "${S[@]}" test -S "/run/$name/control.sock" && break
        st=$("${S[@]}" systemctl is-active "$name.service" || true)
        if [[ $st != active && $st != activating && $st != reloading ]]; then
            break
        fi
        res=$("${S[@]}" systemctl show "$name.service" -p Result --value 2>/dev/null || true)
        if [[ $res == exit-code || $res == signal || $res == core-dump ]]; then
            fails=$((fails + 1))
            [[ $fails -ge 3 ]] && break
        else
            fails=0
        fi
        sleep 0.1
    done
    # "enabled and started" is a claim about the unit's real state:
    # `systemctl enable --now` returning 0 does not imply the unit is active
    # (Type=simple with a failing ExecStartPre/restart loop reports success
    # while the unit sits inactive or activating). Verify it and fail with
    # the unit's own status output when it is not.
    state=$("${S[@]}" systemctl is-active "$name.service" || true)
    if [[ $state != active ]]; then
        "${S[@]}" systemctl status --no-pager "$name.service" >&2 || true
        "${S[@]}" journalctl -u "$name.service" --no-pager -n 20 >&2 || true
        say "unit $name.service is $state, not active (status above); not reporting it started"
        exit 1
    fi
    if ! "${S[@]}" test -S "/run/$name/control.sock"; then
        "${S[@]}" journalctl -u "$name.service" --no-pager -n 20 >&2 || true
        say "the daemon did not listen within 30 s"
        exit 1
    fi
    say "unit $name.service enabled and started (active)"
fi
say "provisioned $name: control socket /run/$name/control.sock"
[[ $name == overlayfs-pipeline ]] ||
    say "clients of this instance set BUILD_SNAPSHOTTER_CONTROL=/run/$name/control.sock (the CLI's default is /run/overlayfs-pipeline/control.sock)"
