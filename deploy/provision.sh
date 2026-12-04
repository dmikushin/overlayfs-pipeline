#!/usr/bin/env bash
# provision.sh [options] -- create (idempotently) the system user and group,
# directories, config, /dev/shm quota and systemd unit of an overlayfs-pipeline
# service. Run as a user with sudo; every privileged step uses `sudo -n`.
#
#   -n NAME     user, group, unit and directory name (default overlayfs-pipeline)
#   -c USER     client user added to the group NAME (repeatable; default: none)
#   -q KIB      hard block quota of NAME on /dev/shm in KiB (required)
#   -p PREFIX   release prefix with a `current` link (default /opt/NAME; see install.sh)
#   -N          do not enable and start the unit
#
# Layout:
#   /var/lib/NAME            0750 NAME:NAME  home; group members traverse to projects
#   /var/lib/NAME/private    0700 NAME:NAME  state/, run/plugin.sock, log/audit.jsonl
#   /var/lib/NAME/private/config.json 0640 root:NAME  the service reads, cannot change it
#   /var/lib/NAME/projects   0750 NAME:NAME  <project>.git (service writes, group reads), <project>.env
#   /dev/shm/NAME            0700 NAME:NAME  backend/, view/, warm trees
#   /run/NAME/control.sock   0660 NAME:NAME  clients = members of group NAME
# A client's existing processes get the new group only with a new login
# session (or `sudo -u USER ...`, which initialises the groups again).
set -euo pipefail

say() { printf 'provision: %s\n' "$*" >&2; }
name=overlayfs-pipeline prefix="" quota="" start=1
clients=()
while getopts n:c:q:p:N opt; do
    case $opt in
        n) name=$OPTARG ;;
        c) clients+=("$OPTARG") ;;
        q) quota=$OPTARG ;;
        p) prefix=$OPTARG ;;
        N) start="" ;;
        *) say "usage: provision.sh [-n NAME] [-c USER]... -q KIB [-p PREFIX] [-N]"; exit 2 ;;
    esac
done
[[ $name =~ ^[a-z][a-z0-9-]*$ ]] || { say "invalid name $name"; exit 2; }
[[ $quota =~ ^[1-9][0-9]*$ ]] || { say "-q KIB (hard block quota on /dev/shm) is required"; exit 2; }
prefix=${prefix:-/opt/$name}
home=/var/lib/$name
store=/dev/shm/$name
bin=$prefix/current/build-snapshotter
[[ -x $bin ]] || { say "$bin is missing: install a release first (install.sh --activate $prefix)"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
S="sudo -n"

getent group "$name" >/dev/null || { $S groupadd --system "$name"; say "group $name created"; }
if ! id -u "$name" >/dev/null 2>&1; then
    $S useradd --system --gid "$name" --home-dir "$home" --no-create-home --shell /usr/bin/nologin "$name"
    say "user $name created"
fi
for client in "${clients[@]}"; do
    if ! id -nG "$client" | tr ' ' '\n' | grep -qx "$name"; then
        $S usermod -aG "$name" "$client"
        say "$client added to group $name (new login sessions get it)"
    fi
done

$S install -d -m 0750 -o "$name" -g "$name" "$home" "$home/projects"
$S install -d -m 0700 -o "$name" -g "$name" "$home/private" "$store" "$store/view"
config=$home/private/config.json
if ! $S test -e "$config"; then
    # Written by the service user (init creates its private directories),
    # then handed to root so the service cannot rewrite its own config.
    $S -u "$name" "$bin" init -config "$config" -root "$store/backend" -socket "$home/private/run/plugin.sock" \
        -state "$home/private/state" -view "$store/view" -log-file "$home/private/log/audit.jsonl" \
        -projects "$home/projects" -user-quota required -required-root refs.heads.main >/dev/null
    say "config $config created"
fi
$S chown "root:$name" "$config"
$S chmod 0640 "$config"

# Own quota: admission (space.go) reads the service's quota, so agents'
# files cannot starve landings and landings cannot fill the agents' quota.
$S setquota -u "$name" 0 "$quota" 0 0 /dev/shm

unit=/etc/systemd/system/$name.service
rendered=$(sed -e "s|@NAME@|$name|g" -e "s|@PREFIX@|$prefix|g" -e "s|@HOME@|$home|g" -e "s|@STORE@|$store|g" "$here/overlayfs-pipeline.service")
if ! $S cmp -s "$unit" <(printf '%s\n' "$rendered") 2>/dev/null; then
    printf '%s\n' "$rendered" | $S tee "$unit" >/dev/null
    $S systemctl daemon-reload
    say "unit $unit written"
fi
if [[ -n $start ]]; then
    $S systemctl enable --now "$name.service" >/dev/null 2>&1 || { $S systemctl status --no-pager "$name.service" >&2; exit 1; }
    say "unit $name.service enabled and started"
fi
say "provisioned $name: control socket /run/$name/control.sock"
