# Sourced by each run.sh. The operator inspects the service state outside bwrap.
demo_main() {
  : "${WORKSPACE_VOLUME_ROOT:?Set the allowed volume root of the service}"
  # Use a disposable service. sudo is only for reading its private FUSE state.
  : "${WORKSPACE_DEMO_STATE:?Set the test service state directory for read-only overlay inspection}"
  # Set BWRAP_PYTHON for the native module and BWRAP_BIN for YAML cache priming.
  if [ "$mode" = cache ]; then
    # A disposable Redis-compatible server and the ccache storage helper (ccache/ccache-storage-redis).
    : "${WORKSPACE_DEMO_REDIS_SERVER:?Set the redis-server or valkey-server binary for the disposable cache}"
    : "${CCACHE_STORAGE_REDIS:?Set the ccache-storage-redis helper binary}"
  fi
  root=$(mktemp -d "$HOME/workspace-demo.XXXXXX")
  prefix=demo-$(basename "$root" | tr '[:upper:].' '[:lower:]-')
  owned=
  redis_pid=
  cache_name=
  cleanup() {
    status=$?
    trap - EXIT
    stop_failed=no
    for role in $owned; do
      if ! run down "$prefix-$role"; then stop_failed=yes; fi
    done
    [ -z "$cache_name" ] || run cache rm "$cache_name" || stop_failed=yes
    # The cache service stops only after every container that used it has stopped.
    if [ -n "$redis_pid" ] && [ "$stop_failed" = no ]; then
      kill "$redis_pid" && wait "$redis_pid" || true
      if kill -0 "$redis_pid" 2>/dev/null; then
        printf '%s: cache server %s did not stop\n' "$prefix" "$redis_pid" >&2; stop_failed=yes
      fi
    fi
    if [ "$stop_failed" = yes ]; then
      printf '%s: could not stop all containers; keeping %s%s\n' "$prefix" "$root" \
        "${redis_pid:+ and the cache server (pid $redis_pid, still running)}" >&2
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

  # Generate only fixture paths and role; preserve native operation order.
  config() {
    python3 - "$here/container.yml" "$root/$1.yml" "$1" "$src" "$exchange" "$socket" "$source_volume" "$cache_name" "${CCACHE_STORAGE_REDIS:-}" <<'PY'
import json, sys, yaml
from pathlib import Path
source, output, role, src, exchange, socket, source_volume, cache_name, helper = sys.argv[1:]
spec = yaml.load(Path(source).read_text(), Loader=yaml.BaseLoader)
spec['options'] += [{'bind': [exchange, '/exchange']}, {'setenv': ['EXAMPLE_ROLE', role]}]
if helper:
    spec['options'].append({'ro-bind': [helper, '/opt/ccache/ccache-storage-redis']})
if role == 'prime':
    # Priming runs without Workspace: bind the source and the cache socket natively.
    del spec['volumes']
    target = spec.pop('caches')[0]['target']
    spec['options'] += [{'ro-bind': [src, '/work/src']}, {'ro-bind': [socket, target]}]
else:
    for volume in spec['volumes']:
        volume['name'] = source_volume
    for cache in spec.get('caches', []):
        cache['name'] = cache_name
Path(output).write_text(json.dumps(spec))
PY
  }
  # One unit's result: EXPECTED 1 = served from the remote cache, 0 = remote miss and compilation.
  # Local storage must stay unused (remote_only).
  stats() {
    awk -v expected="$2" '
      $1 == "direct_cache_hit" || $1 == "preprocessed_cache_hit" { hits += $2; seen++ }
      $1 == "cache_miss" { misses = $2; seen++ }
      $1 == "remote_storage_hit" { rhits = $2; seen++ }
      $1 == "remote_storage_miss" { rmisses = $2; seen++ }
      $1 == "local_storage_hit" || $1 == "local_storage_write" { local += $2; seen++ }
      END { exit !(seen == 7 && hits == expected && misses == 1-expected &&
                   rhits == expected && rmisses == 1-expected && local == 0) }
    ' "$exchange/$1.stats" || {
      printf '%s: %s is not a remote %s\n' "$prefix" "$1" "$([ "$2" = 1 ] && echo hit || echo miss)" >&2
      grep -E 'cache_(hit|miss)|storage_(hit|miss|write|error)' "$exchange/$1.stats" >&2; return 1; }
    printf '%s: %s\n' "$1" "$(awk '$1 ~ /^(direct_cache_hit|cache_miss|remote_storage_(hit|miss|write)|local_storage_write)$/ { printf "%s=%s ", $1, $2 }' "$exchange/$1.stats")"
    # The storage helper, not a builtin backend, serves the container (the first build starts it).
    grep -q 'Server listening' "$exchange/${1%%[-.]*}.helper.log"
  }
  socket=
  if [ "$mode" = cache ]; then
    # A disposable server: Unix socket only, no TCP port, no persistence, bounded memory. Its
    # clients may only read and write ccache keys (the helper's GET/SET/DEL/EXISTS); flushing,
    # configuring or stopping the server is refused. Writes still let any container overwrite any
    # entry: all containers naming this cache trust each other.
    mkdir -m 700 "$root/cache-service" "$root/cache-service/data"
    socket=$root/cache-service/redis.sock
    "$WORKSPACE_DEMO_REDIS_SERVER" --port 0 --unixsocket "$socket" --unixsocketperm 600 \
      --save '' --appendonly no --maxmemory 64mb --maxmemory-policy allkeys-lru --maxclients 32 \
      --dir "$root/cache-service/data" --logfile "$root/cache-service/server.log" \
      --user default reset on nopass resetchannels '~ccache:*' +get +set +del +exists +ping +hello '+client|setinfo' \
      </dev/null >/dev/null 2>&1 &
    redis_pid=$!
    wait_for_socket=0
    while [ ! -S "$socket" ]; do
      kill -0 "$redis_pid" 2>/dev/null && [ "$wait_for_socket" -lt 100 ] || {
        printf '%s: cache server did not create %s; see %s\n' "$prefix" "$socket" "$root/cache-service/server.log" >&2
        return 1; }
      wait_for_socket=$((wait_for_socket + 1)); sleep 0.05
    done
    cache_name=$prefix-cache
    run cache create "$cache_name" "$socket"
    # Prime both units at the exact container build paths.
    config prime
    "${BWRAP_BIN:-bwrap}" "$root/prime.yml"
    stats prime.hello 0
    stats prime.unchanged 0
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
      printf '%s: no FUSE process matched mount %s, %s, %s\n' "$name" "$mounted" "$upper" "$lowers" >&2; return 1;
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
      run ps | awk -v name="$prefix-$role" -v cache="$cache_name:/run/cache/redis.sock" '$1 == name && $4 == cache { found=1 } END { exit !found }'
      printf '%s: hello.c remote miss and compiled; unchanged.c served by the shared cache %s\n' "$role" "$cache_name"
    done
  fi

  touch "$exchange/publish"
  wait_for alice.done
  wait_for bob.done
  if [ "$mode" = cache ]; then
    # Stopping Alice leaves the cache service to Bob.
    run down "$prefix-alice"
    owned=$(printf '%s\n' $owned | grep -vx alice | tr '\n' ' ')
    kill -0 "$redis_pid"
    touch "$exchange/probe"
    wait_for bob.probed
    stats bob-probe.unchanged 1
    stats bob-probe.hello 0
    # Alice's own hello.c result was stored only by Alice's build (priming and Bob compiled other text).
    cmp "$exchange/alice.source" "$exchange/bob-alice.source"
    stats bob-alice.hello 1
    stats bob-alice.unchanged 1
    printf 'After alice is down, bob rebuilt in fresh directories: unchanged.c and Alice-only hello.c served by %s\n' "$cache_name"
  fi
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
