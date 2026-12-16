#!/usr/bin/env bash
# fsread_probe.sh GO_BIN CPP_BIN: compare only fs-read guarded request paths.
set -u

GO=$1
CPP=$2
base=$HOME/scratch/review-fsread/fsread-fx
rm -rf "$base"
mkdir -p "$base"

mk() {
    d=$base/$1
    mkdir -p "$d/root" "$d/state" "$d/view"
    cat >"$d/config.json" <<EOF
{"root":"$d/root","socket":"$d/sock","state":"$d/state","view":"$d/view","control":"$d/control","log_max_bytes":4096,"log_keep":1,"checkpoint_depth":2,"user_quota":"off","maintenance_every":1,"lock_timeout_seconds":1,"publication_wait_seconds":1,"max_clients":1,"sweep_timeout_seconds":1,"reap_interval_seconds":1,"cleanup_timeout_seconds":1,"request_timeout_seconds":2}
EOF
}

mk hungcfg
rm "$base/hungcfg/config.json"
mkfifo "$base/hungcfg/config.json"
mk hungfmt
mkfifo "$base/hungfmt/state/format_version"
mk newfmt
echo 7 >"$base/newfmt/state/format_version"
mk badfmt
echo abc >"$base/badfmt/state/format_version"
mk oldfmt
echo 0 >"$base/oldfmt/state/format_version"
mk unreadcfg
chmod 000 "$base/unreadcfg/config.json"
mk unreadfmt
echo 1 >"$base/unreadfmt/state/format_version"
chmod 000 "$base/unreadfmt/state/format_version"
mk missingcfg
rm "$base/missingcfg/config.json"

mask() {
    sed -E \
        -e 's/pid [0-9]+/pid N/g' \
        -e 's/pid=[0-9]+/pid=N/g' \
        -e 's/release=[0-9a-f]+/release=R/g' \
        -e 's/\(([0-9a-f]{12}) reads/(R reads/g' \
        -e 's/[0-9]+(\.[0-9]+)?(ms|s) \(bound/T (bound/g' \
        -e 's/(request|invocation)[=_ ][^ ]*/\1=X/g' \
        -e 's/time=[^ ]*/time=X/g'
}

cases='hungcfg hungfmt newfmt badfmt oldfmt unreadcfg unreadfmt missingcfg'
cmds='status ps list head config logs explain'
total=0
same=0
for c in $cases; do
    for cmd in $cmds; do
        args=()
        case $cmd in logs|explain) args=(x) ;; esac
        out=$base/out/$c/$cmd
        mkdir -p "$out"
        for impl in go cpp; do
            bin=$GO
            pre=()
            if [ "$impl" = cpp ]; then
                bin=$CPP
                pre=(--request)
            fi
            "$bin" "${pre[@]}" "$cmd" -config "$base/$c/config.json" "${args[@]}" >"$out/$impl.out" 2>"$out/$impl.err" </dev/null
            echo $? >"$out/$impl.code"
            mask <"$out/$impl.out" >"$out/$impl.mout"
            mask <"$out/$impl.err" >"$out/$impl.merr"
        done
        total=$((total + 1))
        result=SAME
        for f in mout merr code; do
            if ! cmp -s "$out/go.$f" "$out/cpp.$f"; then
                result="DIFF($f)"
            fi
        done
        if [ "$result" = SAME ]; then
            same=$((same + 1))
        fi
        printf '%-10s %-8s %s\n' "$c" "$cmd" "$result"
    done
done
# The fs-read helper's stdin decoder is json.Decoder.Decode(&fsReadRequest).
# These are the review-fsread4 extra corpus requests recorded against Go;
# fmt-nostate is deliberately absent because that Go binary itself panics.
helper_cases=(
    'y'
    '}'
    '{"a" x}'
    '{"group":}'
    '5'
    'true'
    '{"group":true}'
    '{"group":[1]}'
    '{"group":"config","config_path":5}'
    '{"group":"config","config_path":[]}'
    '{"group":"config"}'
    '{"group":"zzz"}'
    '{"group":"config","config_path":"/nonexist","x":1e999}'
)
for request in "${helper_cases[@]}"; do
    out=$base/helper/$total
    mkdir -p "$out"
    printf '%s' "$request" | "$GO" fs-read >"$out/go.out" 2>"$out/go.err"
    echo $? >"$out/go.code"
    printf '%s' "$request" | "$CPP" fs-read >"$out/cpp.out" 2>"$out/cpp.err"
    echo $? >"$out/cpp.code"
    total=$((total + 1))
    result=SAME
    for f in out err code; do
        if ! cmp -s "$out/go.$f" "$out/cpp.$f"; then
            result="DIFF($f)"
        fi
    done
    if [ "$result" = SAME ]; then
        same=$((same + 1))
    fi
    printf 'helper     %-8s %s\n' "$request" "$result"
done
printf 'fsread-probe total=%s same=%s diff=%s\n' "$total" "$same" "$((total - same))"
[ "$same" -eq "$total" ]
