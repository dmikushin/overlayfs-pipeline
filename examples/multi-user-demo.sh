# Sourced by each run.sh. The operator inspects the service state outside bwrap.
demo_main() {
  : "${WORKSPACE_VOLUME_ROOT:?Set the allowed volume root of the service}"
  # Use a disposable service. sudo is only for reading its private FUSE state.
  : "${WORKSPACE_DEMO_STATE:?Set the test service state directory for read-only overlay inspection}"
  # Set BWRAP_PYTHON for the native module and BWRAP_BIN for YAML cache priming.
  root=$(mktemp -d "$HOME/workspace-demo.XXXXXX")
  prefix=demo-$(basename "$root" | tr '[:upper:].' '[:lower:]-')
  owned=
  cleanup() {
    status=$?
    trap - EXIT
    stop_failed=no
    for role in $owned; do
      if ! run down "$prefix-$role"; then stop_failed=yes; fi
    done
    if [ "$stop_failed" = yes ]; then
      printf '%s: could not stop all containers; keeping %s\n' "$prefix" "$root" >&2
      [ "$status" -ne 0 ] || status=1
    elif ! rm -rf -- "$root"; then
      printf '%s: could not remove temporary directory %s\n' "$prefix" "$root" >&2
      [ "$status" -ne 0 ] || status=1
    fi
    exit "$status"
  }
  trap cleanup EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM

  src=$root/src
  exchange=$root/exchange
  mkdir "$src" "$exchange"
  cp "$here/CMakeLists.txt" "$here/hello.c" "$src/"
  [ "$mode" != cache ] || cp "$here/unchanged.c" "$src/"
  cp "$here/../multi-user-payload.sh" "$exchange/payload.sh"
  git -C "$src" init -qb main
  git -C "$src" add .
  git -C "$src" -c user.name=Example -c user.email=example@localhost commit -qm Base
  git clone -q --bare "$src" "$exchange/origin.git"
  source_volume=$prefix-src
  cache_volume=$prefix-cache

  # Generate only fixture paths and role; preserve native operation order.
  config() {
    python3 - "$here/container.yml" "$root/$1.yml" "$1" "$mode" "$src" "$exchange" "$root/cache" "$source_volume" "$cache_volume" <<'PY'
import json, sys, yaml
from pathlib import Path
source, output, role, mode, src, exchange, cache, source_volume, cache_volume = sys.argv[1:]
spec = yaml.load(Path(source).read_text(), Loader=yaml.BaseLoader)
spec['options'] += [{'bind': [exchange, '/exchange']}, {'setenv': ['EXAMPLE_ROLE', role]}]
if role == 'prime':
    del spec['volumes']
    spec['options'] += [{'ro-bind': [src, '/work/src']}, {'bind': [cache, '/work/ccache']}]
else:
    for volume in spec['volumes']:
        volume['name'] = cache_volume if volume['target'] == '/work/ccache' else source_volume
Path(output).write_text(json.dumps(spec))
PY
  }
  stats() {
    awk -v expected="$2" '
      $1 == "direct_cache_hit" || $1 == "preprocessed_cache_hit" { hits += $2; seen++ }
      $1 == "cache_miss" { misses = $2; seen++ }
      END { exit !(seen == 3 && hits == expected && misses == 1-expected) }
    ' "$exchange/$1.stats"
  }
  if [ "$mode" = cache ]; then
    # Prime both units at the exact container build paths before importing the cache.
    mkdir "$root/cache"
    config prime
    "${BWRAP_BIN:-bwrap}" "$root/prime.yml"
    stats prime.hello 0
    stats prime.unchanged 0
    # ccache leaves an empty lock directory; Git cannot snapshot it.
    if [ -d "$root/cache/lock" ]; then rmdir "$root/cache/lock"; fi
    # The prototype imports Git HEAD even for a cache base.
    git -C "$root/cache" init -qb main
    git -C "$root/cache" add -f .
    git -C "$root/cache" -c user.name=Example -c user.email=example@localhost commit -qm 'Primed ccache'
    run volume create "$cache_volume" "$root/cache"
  fi
  run volume create "$source_volume" "$src"

  start_role() {
    config "$1"
    run up -f "$root/$1.yml" --name "$prefix-$1"
    owned="$owned $1"
  }
  wait_for() {
    for _ in $(seq 1 100); do
      [ ! -f "$exchange/$1" ] || return 0
      sleep 0.1
    done
    printf '%s: container did not produce %s; inspect its systemd user unit\n' "$prefix" "$1" >&2
    return 1
  }
  start_role alice
  start_role bob
  # Read the base only after both private edits are committed.
  wait_for alice.commit
  wait_for bob.commit
  start_role fresh
  wait_for fresh.source
  cmp "$src/hello.c" "$exchange/fresh.source"
  for role in alice bob; do
    case "$role" in alice) edit=ALICE; other=BOB ;; bob) edit=BOB; other=ALICE ;; esac
    grep -q "${edit}_EDIT" "$exchange/$role.source"
    grep -q "${other}_BASE" "$exchange/$role.source"
    printf '%s sees %s_EDIT and %s_BASE\n' "$role" "$edit" "$other"
  done

  # Inspect real FUSE processes and their backing files from the operator side.
  inspect() {
    name=$prefix-$1
    volume=$2
    id=$(run ps | awk -v name="$name" -v volume="$volume" '$1 == name { n=split($3,a,","); for(i=1;i<=n;i++) if(index(a[i],volume ":")==1) { split(a[i],b,"="); print b[2] } }')
    [ -n "$id" ]
    record=$(sudo -n cat "$WORKSPACE_DEMO_STATE/folders/$id.json")
    mounted=$(printf '%s' "$record" | jq -er .mount)
    upper=$(printf '%s' "$record" | jq -er .store)/upper
    lowers=$(printf '%s' "$record" | jq -er '.lowers | join(":")')
    fstype=$(findmnt -rn --mountpoint "$mounted" -o FSTYPE) || {
      printf '%s: findmnt did not find %s\n' "$name" "$mounted" >&2; return 1;
    }
    case "$fstype" in fuse|fuse.*) ;; *)
      printf '%s: expected a FUSE mount at %s, found %s\n' "$name" "$mounted" "$fstype" >&2; return 1 ;;
    esac
    ps -eww -o comm=,args= | awk -v m="$mounted" -v u="upperdir=$upper" -v l="lowerdir=$lowers" '
      $1 ~ /^fuse-overlayfs/ && index($0,u ",") && index($0,l ",") && $NF == m { found=1 }
      END { exit !found }' || {
      printf '%s: no FUSE process matched mount %s, %s, %s\n' "$name" "$mounted" "$u" "$l" >&2; return 1;
    }
    printf '%s\n%s\n' "$lowers" "$upper" > "$root/$1-$volume.layers"
  }
  for role in alice bob; do inspect "$role" "$source_volume"; done
  {
    IFS= read -r alice_lower; IFS= read -r alice_upper
  } < "$root/alice-$source_volume.layers"
  {
    IFS= read -r bob_lower; IFS= read -r bob_upper
  } < "$root/bob-$source_volume.layers"
  [ "$alice_lower" = "$bob_lower" ] && [ "$alice_upper" != "$bob_upper" ]
  sudo -n cmp "$exchange/alice.source" "$alice_upper/hello.c"
  sudo -n cmp "$exchange/bob.source" "$bob_upper/hello.c"
  for upper in "$alice_upper" "$bob_upper"; do sudo -n test ! -e "$upper/CMakeLists.txt"; done
  sudo -n cmp "$src/hello.c" "${alice_lower%%:*}/hello.c"
  printf 'Shared lower: %s\nAlice upper: %s\nBob upper: %s\n' "$alice_lower" "$alice_upper" "$bob_upper"

  if [ "$mode" = cache ]; then
    for role in alice bob; do
      stats "$role.hello" 0
      stats "$role.unchanged" 1
      inspect "$role" "$cache_volume"
      printf '%s: hello.c miss; unchanged.c hit in the imported cache\n' "$role"
    done
    { IFS= read -r alice_cache; IFS= read -r alice_cache_upper; } < "$root/alice-$cache_volume.layers"
    { IFS= read -r bob_cache; IFS= read -r bob_cache_upper; } < "$root/bob-$cache_volume.layers"
    [ "$alice_cache" = "$bob_cache" ] && [ "$alice_cache_upper" != "$bob_cache_upper" ]
    # Compare the mounted cache lower to the original primed cache, excluding Git metadata.
    sudo -n diff -qr --exclude=.git "$root/cache" "${alice_cache%%:*}"
    printf 'Shared primed cache lower: %s\nAlice cache upper: %s\nBob cache upper: %s\n' \
      "$alice_cache" "$alice_cache_upper" "$bob_cache_upper"
  fi

  touch "$exchange/publish"
  wait_for alice.done
  wait_for bob.done
  alice=$(cat "$exchange/alice.commit")
  bob=$(cat "$exchange/bob.commit")
  rebased=$(cat "$exchange/bob.rebased")
  [ "$bob" != "$rebased" ]
  [ "$(git -C "$exchange/origin.git" rev-parse main)" = "$rebased" ]
  [ "$(git -C "$exchange/origin.git" rev-parse main^)" = "$alice" ]
  git -C "$exchange/origin.git" show main:hello.c > "$root/final.source"
  grep -q ALICE_EDIT "$root/final.source"
  grep -q BOB_EDIT "$root/final.source"
  grep -E '\[rejected\]' "$exchange/bob.push"
  printf 'Bob rebased %s -> %s; origin/main contains both edits\n' "$bob" "$rebased"
}
