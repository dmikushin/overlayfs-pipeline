#!/usr/bin/env bash
# Run the production Go agent client and a passed C++ workspaced binary against
# the same private agent-channel peer. The Go test source stays outside
# internal/ so production Go sources are never edited by this differential test.
set -euo pipefail

if [ "$#" -ne 3 ]; then
    printf 'usage: %s REPOSITORY CPP_WORKSPACED OUTPUT_DIRECTORY\n' "$0" >&2
    exit 2
fi
repo=$1
cpp=$2
out=$3
[ -x "$cpp" ] || { printf 'agent-channel: C++ client is not executable: %s\n' "$cpp" >&2; exit 2; }
mkdir -p "$out"
work="$out/source-$$"
[ ! -e "$work" ] || { printf 'agent-channel: workspace already exists: %s\n' "$work" >&2; exit 1; }
mkdir "$work"
trap 'rm -rf "$work"' EXIT

git -C "$repo" archive --format=tar HEAD | tar -xf - -C "$work"
cp "$repo/tests/agent_channel/agent_channel_test.go" "$work/internal/engine/agent_channel_test.go"
cp "$repo/tests/agent_channel/agent_channel_ext_test.go" "$work/internal/engine/agent_channel_ext_test.go"
(
    cd "$work"
    GO111MODULE=on go build -o "$out/workspaced-go" ./cmd/workspaced
)
run_one() {
    local label=$1
    local client=$2
    local root="$out/$label"
    local ext="$root/ext"
    local transcript="$root/transcript"
    mkdir -p "$ext" "$transcript"
    (
        cd "$work"
        AGENT_CHANNEL_CLIENT="$client" AGENT_CHANNEL_ROOT="$ext" GO111MODULE=on \
            go test ./internal/engine -run '^TestAgentChannelExt$' -count=1
        AGENT_CHANNEL_CLIENT="$client" AGENT_CHANNEL_ROOT="$transcript" GO111MODULE=on \
            go test ./internal/engine -run '^TestAgentChannelTranscript$' -count=1
    )
    { printf '{"ext":'; cat "$ext/result.json"; printf ',"transcript":'; cat "$transcript/result.json"; printf '}\n'; } > "$out/$label.json"
}
run_one go "$out/workspaced-go"
run_one cpp "$cpp"
# Slog timestamps, request ids and client process ids are deliberately fresh per
# run. Every remaining byte is a Go/C++ protocol difference.
normalize() {
    sed -E 's/time=[^ ]*//; s/request=[0-9a-f]{12} invocation=[0-9a-f]{12} pid=[0-9]+//; s#/(go|cpp)/#/<client>/#g'
}
if ! diff -u <(normalize < "$out/go.json") <(normalize < "$out/cpp.json"); then
    printf 'agent-channel: Go and C++ transcripts differ\n' >&2
    exit 1
fi
