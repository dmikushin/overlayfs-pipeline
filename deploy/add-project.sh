#!/usr/bin/env bash
# add-project.sh [-n NAME] PROJECT SOURCE_REPO SETTINGS_FILE -- create the
# canonical bare repository /var/lib/NAME/projects/PROJECT.git from
# SOURCE_REPO (its branches and tags; owned by the service, group-readable)
# and install SETTINGS_FILE as PROJECT.env (root:NAME 0640: the service reads
# it, only an operator changes it). projects/ is root's, so the service can
# write inside PROJECT.git but cannot rename anything in projects/. Refuses an
# existing project. Add PROJECT.refs.heads.main to the config's
# required_roots (provision.sh -P PROJECT when the config is created).
set -euo pipefail

say() { printf 'add-project: %s\n' "$*" >&2; }
name=overlayfs-pipeline
[[ ${1:-} == -n ]] && { name=$2; shift 2; }
(( $# == 3 )) || { say "usage: add-project.sh [-n NAME] PROJECT SOURCE_REPO SETTINGS_FILE"; exit 2; }
project=$1 source=$2 settings=$3
[[ $project =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || { say "invalid project name $project"; exit 2; }
projects=/var/lib/$name/projects
# Every privileged step runs as root with an empty environment and the
# system's PATH only: sudo here keeps the caller's PATH, so a relative tool
# name would resolve through directories the caller can write.
S=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin HOME=/root)
as_user() { local user=$1; shift; /usr/bin/sudo -n -u "$user" /usr/bin/env -i PATH=/usr/bin:/bin "$@"; }
"${S[@]}" test ! -e "$projects/$project.git" || { say "$projects/$project.git exists"; exit 1; }
# Cloned by root (the source may be private to its owner), then handed over.
"${S[@]}" git clone -q --bare --no-local "$source" "$projects/$project.git.new"
"${S[@]}" git -C "$projects/$project.git.new" config core.sharedRepository 0640
"${S[@]}" git -C "$projects/$project.git.new" config receive.denyNonFastForwards true
"${S[@]}" chown -R "$name:$name" "$projects/$project.git.new"
"${S[@]}" chmod -R g+rX,g-w,o-rwx "$projects/$project.git.new"
"${S[@]}" mv -T "$projects/$project.git.new" "$projects/$project.git"
"${S[@]}" install -m 0640 -o root -g "$name" "$settings" "$projects/$project.env"
say "project $project: $projects/$project.git and $projects/$project.env"
