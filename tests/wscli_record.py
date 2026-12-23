#!/usr/bin/env python3
"""Record the Go workspace front-end and verify wscore_client against it.

The recorder owns a Unix socket under its temporary directory, reads the exact
JSON request line the client sends, and returns scripted control replies.
It never uses a socket below /run.  `--record` runs only the Go oracle;
`--verify` runs only the C++ client and compares all observable results.
"""
import argparse
import base64
import fcntl
import hashlib
import json
import os
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time


CASES = [
    ("empty", []),
    ("help", ["--help"]),
    ("unknown", ["frobnicate"]),
    ("status", ["status"]),
    ("status-flags", ["status", "-json"]),
    ("explain", ["explain", "0123456789ab"]),
    ("list", ["list"]),
    ("head", ["head"]),
    ("config-project", ["config", "alpha"]),
    ("config-flags", ["config", "-json", "alpha"]),
    ("service-logs-request", ["service-logs", "0123456789ab"]),
    ("service-logs-project", ["service-logs", "alpha"]),
    ("service-logs-flags", ["service-logs", "-full-argv", "alpha"]),
    ("sweep", ["sweep", "-json"]),
    ("sweep-apply", ["sweep", "-apply"]),
    ("sweep-after-dash", ["sweep", "--", "-apply"]),
    ("folder-ls", ["folder", "ls"]),
    ("folder-ls-json", ["folder", "ls", "-json"]),
    ("folder-release", ["folder", "release", "folder-123"]),
    ("folder-status", ["folder", "status", "folder-123"]),
    ("folder-create", ["folder", "create", "-project", "alpha", "-name", "folder-123"]),
    ("folder-create-json", ["folder", "create", "-project=alpha", "-name=folder-123", "-json"]),
    ("folder-lease", ["folder", "lease", "folder-123", "-pid", "42", "-label", "worker", "-json"]),
    ("folder-unlease", ["folder", "unlease", "folder-123", "-pid=42"]),
    ("folder-rechain", ["folder", "rechain", "folder-123", "-base", "HEAD", "-json"]),
    ("folder-rechain-hex", ["folder", "rechain", "folder-123", "-base", "0123456789abcdef0123456789abcdef01234567"]),
    ("folder-help", ["folder", "-h"]),
    ("folder-create-help", ["folder", "create", "-h"]),
    ("folder-status-json-after", ["folder", "status", "folder-123", "-json"]),
    ("folder-json-before-id", ["folder", "release", "-json", "folder-123"]),
    ("folder-create-dashdash", ["folder", "create", "--project", "alpha", "--name", "folder-123"]),
    ("folder-create-noname", ["folder", "create", "-project", "alpha"]),
    ("folder-lease-nopid", ["folder", "lease", "folder-123"]),
    ("folder-lease-label-equals", ["folder", "lease", "folder-123", "-pid", "42", "-label=worker"]),
    ("folder-release-two", ["folder", "release", "a", "b"]),
    ("folder-ls-extra", ["folder", "ls", "x"]),
    ("folder-rechain-nobase", ["folder", "rechain", "folder-123"]),
    ("folder-create-base-published", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("folder-create-base-submodule", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("folder-create-base-equal-published", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("up-file", ["up", "-f", "project.yml"]),
    ("up-file-equals", ["up", "-f=project.yml"]),
    # Additional Go-flag cases from the independent probe.  These remain in
    # this checked-in oracle rather than relying on its ad-hoc driver.
    ("folder-json-equals-true", ["folder", "ls", "-json=true"]),
    ("folder-pid-nonint", ["folder", "lease", "folder-123", "-pid", "abc"]),
    ("folder-pid-leading-zero", ["folder", "unlease", "folder-123", "--pid=007"]),
    ("folder-dashdash-positional", ["folder", "release", "--", "-x"]),
    ("folder-undefined-flag", ["folder", "status", "folder-123", "-zap"]),
    ("folder-help-late", ["folder", "create", "-project", "alpha", "-h"]),
    ("folder-need-project", ["folder", "create", "--project"]),
    ("folder-rechain-bad-revision", ["folder", "rechain", "folder-123", "-base", "nosuchrev"]),
    ("folder-rechain-revision", ["folder", "rechain", "folder-123", "-base=HEAD", "-json"]),
    ("folder-create-generated", ["folder", "create", "-project=alpha"]),
    ("folder-create-bad-revision", ["folder", "create", "-project", "alpha", "-base", "nosuch"]),
    ("up-positional-then-flag", ["up", "extra", "-f", "nope.yml"]),
    ("up-f-needs-argument", ["up", "-f"]),
    ("up-dir-slash", ["up", "-dir", "d/", "-f", "nope.yml"]),
    ("up-dir-dot", ["up", "-dir", ".", "-f", "nope.yml"]),
    ("up-dashdash", ["up", "--", "-f", "nope.yml"]),
    ("up-container-help", ["up", "-name", "x", "-h"]),
    # probe3's Go-flag corner cases (c01-c24).
    ("folder-json-false-separate", ["folder", "ls", "-json", "false"]),
    ("folder-pid-equals-negative", ["folder", "lease", "folder-123", "-pid=-1"]),
    ("folder-pid-hex", ["folder", "lease", "folder-123", "-pid", "0x10"]),
    ("folder-pid-2pow32p1", ["folder", "lease", "folder-123", "-pid", "4294967297"]),
    ("folder-pid-leading-space", ["folder", "lease", "folder-123", "-pid", " 7"]),
    ("folder-pid-binary", ["folder", "lease", "folder-123", "-pid", "0b101"]),
    ("folder-pid-underscore", ["folder", "lease", "folder-123", "-pid", "1_000"]),
    ("folder-pid-overflow", ["folder", "lease", "folder-123", "-pid", "99999999999999999999"]),
    ("folder-unlease-pid-plus", ["folder", "unlease", "folder-123", "-pid", "+7"]),
    ("folder-label-repeat", ["folder", "lease", "folder-123", "-label", "a", "--label=b", "-pid", "3"]),
    ("folder-release-dash", ["folder", "release", "-"]),
    ("folder-create-empty-name", ["folder", "create", "--name=", "-project", "alpha"]),
    ("folder-label-unicode", ["folder", "lease", "folder-123", "-pid", "5", "-label", "naïve-✓-😀"]),
    ("folder-status-long-id", ["folder", "status", "x" * 100000]),
    ("folder-json-invalid", ["folder", "ls", "-json=maybe"]),
    ("up-f-repeat", ["up", "-f", "nope.yml", "-f", "project.yml"]),
    ("up-source-empty", ["up", "-source=", "-f", "project.yml"]),
    ("up-dash", ["up", "-"]),
    ("up-dir-empty", ["up", "-dir=", "-f", "project.yml"]),
    ("up-bad-syntax", ["up", "--=x"]),
    ("up-long-f", ["up", "-f", "x" * 100000]),
    ("up-unicode-f", ["up", "-f", "проект.yml"]),
    ("up-name-empty-help", ["up", "--name=", "-h"]),
    ("folder-pid-octal", ["folder", "lease", "folder-123", "-pid", "010"]),
    # `workspace git` (internal/engine/workspace_git.go): refusal forms,
    # `git ls` and `git rm` against scripted daemon replies, and
    # `git create` sending the project file and source streams.
    ("git-bare", ["git"]),
    ("git-unknown-sub", ["git", "status"]),
    ("git-ls-extra", ["git", "ls", "extra"]),
    ("git-rm-noargs", ["git", "rm"]),
    ("git-rm-two", ["git", "rm", "a", "b"]),
    ("git-create-noargs", ["git", "create"]),
    ("git-create-onearg", ["git", "create", "v"]),
    ("git-create-three", ["git", "create", "v", "ROOT/repo", "extra"]),
    ("git-create-bad-name", ["git", "create", "Bad", "ROOT/repo"]),
    ("git-create-name-49", ["git", "create", "a" * 49, "ROOT/repo"]),
    ("git-create-name-48", ["git", "create", "a" * 48, "ROOT/nope", "--git-root", "ROOT/gits"]),
    ("git-create-missing-root", ["git", "create", "v", "ROOT/repo"]),
    ("git-create-empty-root", ["git", "create", "--git-root=", "v", "ROOT/repo"]),
    ("git-create-flag-novalue", ["git", "create", "v", "ROOT/repo", "--git-root"]),
    ("git-create-dir-absent", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/absent"]),
    ("git-create-dir-file", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/plainfile"]),
    ("git-rm-bad-name", ["git", "rm", "Bad"]),
    ("git-rm-name-49", ["git", "rm", "a" * 49]),
    ("git-rm-name-65", ["git", "rm", "a" * 65]),
    ("git-ls-basic", ["git", "ls"]),
    ("git-ls-trim", ["git", "ls"]),
    ("git-ls-empty", ["git", "ls"]),
    ("git-ls-project-fails", ["git", "ls"]),
    ("git-ls-project-refused", ["git", "ls"]),
    ("git-ls-folder-no-json", ["git", "ls"]),
    ("git-ls-folder-bad-json", ["git", "ls"]),
    ("git-ls-folder-fails", ["git", "ls"]),
    ("git-ls-root-flag", ["git", "--git-root", "ROOT/gits", "ls"]),
    ("git-rm-absent", ["git", "rm", "vola"]),
    ("git-rm-referenced-container", ["git", "rm", "vola"]),
    ("git-rm-referenced-nocontainer", ["git", "rm", "vola"]),
    ("git-rm-referenced-two", ["git", "rm", "vola"]),
    ("git-rm-state-invalid", ["git", "rm", "vola"]),
    ("git-rm-other-project", ["git", "rm", "vola"]),
    ("git-rm-remove", ["git", "rm", "vola"]),
    ("git-rm-down-fails", ["git", "rm", "vola"]),
    ("git-rm-down-refused", ["git", "rm", "vola"]),
    ("git-create-ok", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-ok-equals", ["git", "create", "--git-root=ROOT/gits", "v", "gitrepo"]),
    ("git-create-ok-flag-last", ["git", "create", "v", "gitrepo", "--git-root", "ROOT/gits"]),
    ("git-create-ok-env", ["git", "create", "v", "gitrepo"]),
    ("git-create-trailing-slash", ["git", "create", "--git-root", "ROOT/gits///", "v", "gitrepo"]),
    ("git-create-dot-dir", ["git", "create", "--git-root", "ROOT/gits", "v", "."]),
    ("git-create-up-fails", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-up-refused", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-not-repo", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/plain"]),
    ("git-create-runtime-blocked", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    # `workspace overlay` (internal/engine/workspace_overlay.go): dispatch and
    # manual --git-root refusals, create/ls/rm against scripted daemon replies,
    # name rules, missing overlays, help at each level and the non-owner purge
    # refusal of ruling R2.
    ("overlay-bare", ["overlay"]),
    ("overlay-h", ["overlay", "-h"]),
    ("overlay-help", ["overlay", "--help"]),
    ("overlay-help-word", ["overlay", "help"]),
    ("overlay-ls-extra", ["overlay", "ls", "extra"]),
    ("overlay-ls-h", ["overlay", "ls", "-h"]),
    ("overlay-rm-noargs", ["overlay", "rm"]),
    ("overlay-rm-h", ["overlay", "rm", "-h"]),
    ("overlay-rm-two", ["overlay", "rm", "a", "b"]),
    ("overlay-rm-bad-name", ["overlay", "rm", "Bad"]),
    ("overlay-rm-name-65", ["overlay", "rm", "a" * 65]),
    ("overlay-rm-name-49-absent", ["overlay", "rm", "a" * 49]),
    ("overlay-rm-absent", ["overlay", "rm", "vola"]),
    ("overlay-rm-git-kind", ["overlay", "rm", "vola"]),
    ("overlay-rm-referenced-container", ["overlay", "rm", "vola"]),
    ("overlay-rm-referenced-nocontainer", ["overlay", "rm", "vola"]),
    ("overlay-rm-referenced-two", ["overlay", "rm", "vola"]),
    ("overlay-rm-state-invalid", ["overlay", "rm", "vola"]),
    ("overlay-rm-other-project", ["overlay", "rm", "vola"]),
    ("overlay-rm-remove", ["overlay", "rm", "vola"]),
    ("overlay-rm-down-fails", ["overlay", "rm", "vola"]),
    ("overlay-rm-down-refused", ["overlay", "rm", "vola"]),
    ("overlay-create-noargs", ["overlay", "create"]),
    ("overlay-create-one", ["overlay", "create", "v"]),
    ("overlay-create-h", ["overlay", "create", "-h"]),
    ("overlay-create-h-three", ["overlay", "create", "-h", "v", "ROOT/src"]),
    ("overlay-create-three", ["overlay", "create", "v", "ROOT/src", "extra"]),
    ("overlay-create-flag-novalue", ["overlay", "create", "v", "ROOT/src", "--git-root"]),
    ("overlay-create-missing-root", ["overlay", "create", "v", "ROOT/src"]),
    ("overlay-create-empty-root", ["overlay", "create", "--git-root=", "v", "ROOT/src"]),
    ("overlay-create-bad-name", ["overlay", "create", "Bad", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-name-49", ["overlay", "create", "a" * 49, "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-dir-absent", ["overlay", "create", "v", "ROOT/absent", "--git-root", "ROOT/gits"]),
    ("overlay-create-dir-file", ["overlay", "create", "v", "ROOT/plainfile", "--git-root", "ROOT/gits"]),
    ("overlay-create-runtime-blocked", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-tmp-missing", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-fifo", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-socket", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-ok", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-ok-equals", ["overlay", "create", "v", "ROOT/src", "--git-root=ROOT/gits///"]),
    ("overlay-create-root-first", ["overlay", "create", "--git-root", "ROOT/gits", "v", "ROOT/src"]),
    ("overlay-create-relative", ["overlay", "create", "v", "src", "--git-root", "ROOT/gits"]),
    ("overlay-create-name-48", ["overlay", "create", "a" * 48, "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-up-fails", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-create-up-refused", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    ("overlay-ls-basic", ["overlay", "ls"]),
    ("overlay-ls-empty", ["overlay", "ls"]),
    ("overlay-ls-trim", ["overlay", "ls"]),
    ("overlay-ls-kind-error", ["overlay", "ls"]),
    ("overlay-ls-project-fails", ["overlay", "ls"]),
    ("overlay-ls-project-refused", ["overlay", "ls"]),
    ("overlay-ls-folder-fails", ["overlay", "ls"]),
    ("overlay-ls-folder-bad-json", ["overlay", "ls"]),
    # `workspace ps` (workspace.go:workspacePs): argument refusal, empty
    # list, records in the various unit states, unit query errors, record
    # errors, blocked state directory and missing systemctl.
    ("ps", ["ps"]),
    ("ps-extra", ["ps", "x"]),
    ("ps-help", ["ps", "-h"]),
    ("ps-records", ["ps"]),
    ("ps-name-field", ["ps"]),
    ("ps-unit-error", ["ps"]),
    ("ps-unit-noactive", ["ps"]),
    ("ps-unit-error-notfound", ["ps"]),
    ("ps-record-invalid", ["ps"]),
    ("ps-record-dir", ["ps"]),
    ("ps-state-blocked", ["ps"]),
    ("ps-no-systemctl", ["ps"]),
    ("ps-home-missing", ["ps"]),
    ("ps-record-empty", ["ps"]),
    ("ps-record-truncated", ["ps"]),
    ("ps-record-garbage", ["ps"]),
    ("ps-record-wrong-type", ["ps"]),
    # `workspace down` (workspace.go:workspaceDown): argument refusals, the
    # record lock, the stop+show unit confirmation, reset-failed, the folder
    # lease drop through `folder -op ls -json` and `folder -op unlease`, the
    # down line, and the failures of record, state directory, systemctl and
    # folder replies.
    ("down-noargs", ["down"]),
    ("down-two", ["down", "a", "b"]),
    ("down-absent", ["down", "vola"]),
    ("down-bad-name", ["down", "Bad"]),
    ("down-name-slash", ["down", "a/b"]),
    ("down-record-invalid", ["down", "c1"]),
    ("down-record-dir", ["down", "c1"]),
    ("down-state-blocked", ["down", "c1"]),
    ("down-home-missing", ["down", "c1"]),
    ("down-active", ["down", "c1"]),
    ("down-inactive", ["down", "c1"]),
    ("down-failed", ["down", "c1"]),
    ("down-notfound", ["down", "c1"]),
    ("down-error-notfound", ["down", "c1"]),
    ("down-sticky", ["down", "c1"]),
    ("down-stop-fail", ["down", "c1"]),
    ("down-unit-error", ["down", "c1"]),
    ("down-unit-noactive", ["down", "c1"]),
    ("down-folders-fails", ["down", "c1"]),
    ("down-folders-bad-json", ["down", "c1"]),
    ("down-folders-lease-string", ["down", "c1"]),
    ("down-folders-lease-pid-string", ["down", "c1"]),
    ("down-lock-busy", ["down", "c1"]),
    ("down-uid-other", ["down", "c1"]),
    ("down-no-systemctl", ["down", "c1"]),
    # A record encoding/json refuses: empty, truncated, garbage and a
    # wrong-typed field, through down, ps and logs.
    ("down-record-empty", ["down", "c1"]),
    ("down-record-truncated", ["down", "c1"]),
    ("down-record-garbage", ["down", "c1"]),
    ("down-record-wrong-type", ["down", "c1"]),
    # `workspace logs` (internal/engine/workspace_logs.go): argv and name
    # refusals, the record lookup and uid refusal, the log file (content,
    # empty, missing, directory), and the unit's systemd result lines.
    ("logs-noargs", ["logs"]),
    ("logs-two", ["logs", "c1", "c2"]),
    ("logs-flag-like", ["logs", "-h"]),
    ("logs-dashdash", ["logs", "--"]),
    ("logs-bad-name", ["logs", "Bad"]),
    ("logs-name-empty", ["logs", ""]),
    ("logs-name-49", ["logs", "a" * 49]),
    ("logs-name-48", ["logs", "a" * 48]),
    ("logs-absent", ["logs", "vola"]),
    ("logs-other-uid", ["logs", "c1"]),
    ("logs-output-failed", ["logs", "c1"]),
    ("logs-output-short", ["logs", "c1"]),
    ("logs-output-large", ["logs", "c1"]),
    ("logs-empty-log", ["logs", "c1"]),
    ("logs-missing-log", ["logs", "c1"]),
    ("logs-log-unreadable", ["logs", "c1"]),
    ("logs-unit-active", ["logs", "c1"]),
    ("logs-unit-partial", ["logs", "c1"]),
    ("logs-unit-noactive", ["logs", "c1"]),
    ("logs-unit-error", ["logs", "c1"]),
    ("logs-unit-error-notfound", ["logs", "c1"]),
    ("logs-unit-unknown", ["logs", "k1"]),
    ("logs-record-invalid", ["logs", "c1"]),
    ("logs-state-blocked", ["logs", "c1"]),
    ("logs-runtime-blocked", ["logs", "c1"]),
    ("logs-no-systemctl", ["logs", "c1"]),
    ("logs-record-empty", ["logs", "c1"]),
    ("logs-record-truncated", ["logs", "c1"]),
    ("logs-record-garbage", ["logs", "c1"]),
    ("logs-record-wrong-type", ["logs", "c1"]),
    # `workspace agent` (workspace_command.go:79-83, folder_agent.go:agentClient):
    # the folder's agent channel socket, its request frames and pack payload,
    # the subcommands, replies, refusal and error texts, and explain's
    # revision resolution through git.
    ("agent-noargs", ["agent"]),
    ("agent-help", ["agent", "-h"]),
    ("agent-bogus-flag", ["agent", "-bogus"]),
    ("agent-dashdash", ["agent", "--", "status"]),
    ("agent-dash-word", ["agent", "-"]),
    ("agent-status", ["agent", "status"]),
    ("agent-status-output", ["agent", "status"]),
    ("agent-status-refused", ["agent", "status"]),
    ("agent-status-exit", ["agent", "status"]),
    ("agent-ls", ["agent", "ls"]),
    ("agent-ls-json", ["agent", "ls", "-json"]),
    ("agent-ls-json-output", ["agent", "ls", "-json"]),
    ("agent-status-after-flags", ["agent", "status", "-json"]),
    ("agent-sync-outside", ["agent", "sync"]),
    ("agent-sync-repo", ["agent", "sync"]),
    ("agent-sync-tmp-missing", ["agent", "sync"]),
    ("agent-explain-oid", ["agent", "explain", "0123456789abcdef0123456789abcdef01234567"]),
    ("agent-explain-request", ["agent", "explain", "0123456789ab"]),
    ("agent-explain-rev", ["agent", "explain", "HEAD"]),
    ("agent-explain-bad-rev", ["agent", "explain", "nosuchrev"]),
    ("agent-undelete", ["agent", "undelete"]),
    ("agent-undelete-paths", ["agent", "undelete", "a.txt", "dir/b.txt"]),
    ("agent-undelete-dash", ["agent", "undelete", "--", "-x"]),
    ("agent-connect-missing", ["agent", "status"]),
    # WSSIGNAL step 3 (tests/WSSIGNAL-PLAN.md): the agent channel is one more
    # control-style call under Go's process-wide context; SIGTERM during its
    # gated reply reports the INFO `cancelled` line with op=agent.
    ("agent-cancel-status-sigterm", ["agent", "status"]),
    ("agent-cancel-sync-sigterm", ["agent", "sync"]),
    # `workspace rm` (internal/engine/workspace_rm.go): flag parsing anywhere,
    # name rule and usage refusals, record lookup and uid check, unit state and
    # the systemctl show/reset-failed calls, folder lease and cleanliness
    # refusals from the last shadow, --discard, release calls and the record's
    # removal.
    ("rm-noargs", ["rm"]),
    ("rm-two", ["rm", "c1", "c2"]),
    ("rm-discard-only", ["rm", "--discard"]),
    ("rm-unknown-flag", ["rm", "--force", "c1"]),
    ("rm-dashdash", ["rm", "--", "c1"]),
    ("rm-dash-word", ["rm", "-"]),
    ("rm-bad-name", ["rm", "Bad"]),
    ("rm-name-49", ["rm", "a" * 49]),
    ("rm-name-48", ["rm", "a" * 48]),
    ("rm-absent", ["rm", "vola"]),
    ("rm-other-uid", ["rm", "c1"]),
    ("rm-record-invalid", ["rm", "c1"]),
    ("rm-state-blocked", ["rm", "c1"]),
    ("rm-unit-active", ["rm", "c1"]),
    ("rm-unit-activating", ["rm", "c1"]),
    ("rm-unit-deactivating", ["rm", "c1"]),
    ("rm-unit-reloading", ["rm", "c1"]),
    ("rm-unit-failed", ["rm", "c1"]),
    ("rm-unit-error", ["rm", "c1"]),
    ("rm-unit-noactive", ["rm", "c1"]),
    ("rm-unit-unknown", ["rm", "c1"]),
    ("rm-no-systemctl", ["rm", "c1"]),
    ("rm-leased", ["rm", "c1"]),
    ("rm-lease-dead", ["rm", "c1"]),
    ("rm-dirty", ["rm", "c1"]),
    ("rm-git-work", ["rm", "c1"]),
    ("rm-ignored-work", ["rm", "c1"]),
    ("rm-noshadow", ["rm", "c1"]),
    ("rm-shadow-null", ["rm", "c1"]),
    ("rm-folder-absent", ["rm", "c1"]),
    ("rm-multi-dirty", ["rm", "c1"]),
    ("rm-folder-ls-fails", ["rm", "c1"]),
    ("rm-folder-bad-json", ["rm", "c1"]),
    ("rm-folder-shadow-bad-type", ["rm", "c1"]),
    ("rm-folder-git-work-elem", ["rm", "c1"]),
    # An overlay folder: the service's reading of its upper (`changes`) decides, not a shadow.
    ("rm-changes-clean", ["rm", "c1"]),
    ("rm-changes-file", ["rm", "c1"]),
    ("rm-changes-unreadable", ["rm", "c1"]),
    ("rm-changes-null", ["rm", "c1"]),
    ("rm-changes-empty", ["rm", "c1"]),
    ("rm-changes-bad-type", ["rm", "c1"]),
    ("rm-changes-bad-clean", ["rm", "c1"]),
    ("rm-changes-bad-paths", ["rm", "c1"]),
    ("rm-changes-bad-path-elem", ["rm", "c1"]),
    ("rm-changes-bad-error", ["rm", "c1"]),
    ("rm-discard", ["rm", "--discard", "c1"]),
    ("rm-discard-after", ["rm", "c1", "--discard"]),
    ("rm-discard-single-dash", ["rm", "-discard", "c1"]),
    ("rm-remove", ["rm", "c1"]),
    ("rm-remove-two-folders", ["rm", "c1"]),
    ("rm-release-fails", ["rm", "c1"]),
    ("rm-release-refused", ["rm", "c1"]),
    # `workspace run-container` (internal/engine/workspace_bridge.go): flags
    # and usage, record and handshake refusals, and the simple bridge path with
    # a fake bwrap in case_root/bin that records its argv, environment and the
    # run document it was handed. The recorder answers the bridge's folder
    # lease, ls and unlease calls with its own socket; @HARNESS_PID@ is the
    # recorder process, which the bridge polls as the up pid, and the folder
    # lease pid in the script is filled from SO_PEERCRED.
    ("rc-empty", ["run-container"]),
    ("rc-help", ["run-container", "-h"]),
    ("rc-unknown-flag", ["run-container", "--bogus"]),
    ("rc-flag-novalue", ["run-container", "--up-pid"]),
    ("rc-up-pid-zero", ["run-container", "--up-pid", "0", "c1"]),
    ("rc-two-names", ["run-container", "--up-pid", "@HARNESS_PID@", "c1", "c2"]),
    ("rc-no-record", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-other-uid", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-no-fifo", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-no-bwrap", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-simple", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-simple-exit", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-bwrap-flag", ["run-container", "--up-pid", "@HARNESS_PID@", "--bwrap", "ROOT/bin/bwrap", "c1"]),
    ("rc-bwrap-env", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-control-socket", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # Part 2 step 10 (tests/WSCRC-PLAN.md): the lease renewal thread and the
    # lease error lines. `rc-lease-renew` and `rc-lease-renew-fail` hold the
    # fake bwrap until the recorder has seen the renewal call and touches
    # tmp/renewed; idle_seconds 3 then gives a 1 s renew interval and leaves
    # the sandbox 1 s to exit before a second tick.
    ("rc-lease-renew", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-lease-renew-fail", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-lease-refused", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-lease-bad-json", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-lease-unlease-fail", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # Part 2 step 11 (tests/WSCRC-PLAN.md): the full run document: overlay and
    # multiple git attachments, the git worktree selection and its refusals,
    # the cache socket ro-binds and caches' refusals, and the folder ls reply
    # refusals.
    ("rc-overlay-only", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-git-beside-overlay", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-multi-git", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-worktree-none", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-no-mount", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-unleased", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-no-repo-mount", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-overlap", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cache-bind", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cache-missing", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cache-changed", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-ls-bad-json", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-ls-non-json", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # Part 2 step 12 (tests/WSCRC-PLAN.md): the native document's json.Unmarshal
    # into map[string]any (numbers become float64), non-object native and
    # non-array options, the absent native document, and the wrong-typed
    # folder ls views.
    ("rc-native-number", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-native-not-object", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-options-not-array", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-no-native", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-folders-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-item-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-mount-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-lease-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-pid-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-view-store-type", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # Part 2 step 13 (tests/WSCRC-PLAN.md): signals, cancellation and the
    # marker/write failures. The signal cases have the fake bwrap touch
    # tmp/started and then sleep; the recorder sends the signal once the
    # marker exists (or once the bridge has opened the cancel case's fifo).
    ("rc-sigterm", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-sighup", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-sigint", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-child-signaled", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-ready-fail", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-yml-write-fail", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cancel-handshake", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # Part 2 step 14 (tests/WSCRC-PLAN.md): the record and handshake failure
    # matrix, SIGTERM during the handshake, and cancellation while a lease or
    # ls control call waits for its reply (the recorder gates the reply until
    # the signal sender has signalled the bridge).
    ("rc-record-invalid", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-up-gone", ["run-container", "--up-pid", "2147483647", "c1"]),
    ("rc-handshake-blocked", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-state-blocked", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-home-missing", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cancel-sigterm", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cancel-lease", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-cancel-ls", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # The review's four Go divergences (FINDINGS.md rc-p02, rc-p10, rc-p11,
    # rc-p12): lease renewal after SIGTERM, a stop signal while the bridge is
    # blocked opening the .yml fifo, duplicate native document keys, and a
    # case-folded `folder ls -json` reply.
    ("rc-renew-after-sigterm", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-sigterm-before-spawn", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-dup-chdir-keys", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    ("rc-ls-case-insensitive", ["run-container", "--up-pid", "@HARNESS_PID@", "c1"]),
    # `workspace up -name/--name` (internal/engine/workspace_up.go, Part 1 of
    # tests/WSCLIUP-PLAN.md): flags and usage, the container file and its
    # native check through a fake bwrap, the container lock, the scripted
    # systemd user manager's unit states, cache socket resolution, and the
    # record/folder requests against the scripted control socket.
    ("up-name-no-file", ["up", "-name", "c1"]),
    ("up-name-empty-name", ["up", "--name=", "-f", "ROOT/c1.yml"]),
    ("up-name-f-missing-value", ["up", "--name", "c1", "-f"]),
    ("up-name-unknown-flag", ["up", "-zap", "-name", "c1", "-f", "ROOT/c1.yml"]),
    ("up-name-extra-arg", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "extra"]),
    ("up-name-positional-first", ["up", "extra", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-equals", ["up", "--name=c1", "-f=ROOT/c1.yml"]),
    ("up-name-bad-name-upper", ["up", "-f", "ROOT/missing.yml", "--name", "C1"]),
    ("up-name-bad-name-49", ["up", "-f", "ROOT/missing.yml", "--name", "a" * 49]),
    ("up-name-bad-name-leading-dash", ["up", "-f", "ROOT/missing.yml", "--name=-x"]),
    ("up-name-bad-name-slash", ["up", "-f", "ROOT/missing.yml", "--name", "a/b"]),
    ("up-name-file-missing", ["up", "-f", "ROOT/missing.yml", "--name", "c1"]),
    ("up-name-file-dir", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-empty", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-null", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-list", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-syntax-flow", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-syntax-tab", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-anchor", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-tag", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-merge", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-dup-key", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-volumes", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-yaml-multidoc", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-mount-not-list", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-not-map", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-bad-name", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-repeat-name", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-target-rel", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-target-root", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-target-dot", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-overlap", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-mount-overlay-rules", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-native-doc", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-check-refused", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-check-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/missing-bwrap"]),
    ("up-name-check-bare-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-check-env-bwrap", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-check-path-bwrap", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-check-ok-then-ls-fails", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-runtime-blocked", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-state-blocked", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-home-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-lock-busy", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-record-invalid", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-active", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-activating", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-deactivating", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-reloading", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-inactive", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-failed", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-error", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-noactive", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unit-error-notfound", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-systemctl-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-ls-fails", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-ls-non-json", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-ls-bad-type", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-folder-other-project", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-folder-overlay-other-project", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-create-refused", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-create-partial", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-existing-then-refused", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-record-restored-other-uid", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-record-bad", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-record-type", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-inode-type", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-top-list", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-socket-absent", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-not-socket", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-control-socket", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-replaced", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cache-ok", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    # Part 2 step 10 (tests/WSCLIUP-PLAN.md): the handshake files, the unit's
    # argv/env via a fake systemd-run, the MainPID and lease requests, the
    # `go` fifo and READY wait, and the unwind of a started unit.
    ("up-name-fifo-exists", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-simple", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-record-mixed", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-lease-refused", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-lease-partial", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-no-mainpid", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-systemd-run-failed", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-systemd-run-missing", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-start-failed-log", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-unwind-stop-unconfirmed", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    # Step 13 and the remaining caveats: root/effective-uid refusal under
    # `unshare -r`, the release's bin/bwrap beside the executable, the cancelled
    # context in the release-go and READY loops, and the 2000-byte log tail.
    ("up-name-root-userns", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-release-bwrap", ["up", "-f", "ROOT/c1.yml", "--name", "c1"]),
    ("up-name-cancel-release-go", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cancel-wait-ready", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    # A stop signal while a folder control call waits for its reply: the call
    # is cancelled (Go's callRequestReply closes the connection) and nothing
    # after it runs, not systemd-run, not another control call.
    ("up-name-cancel-create", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-cancel-ls", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-start-failed-log-long", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    # SIGTERM while the stand-in systemd-run or bwrap --check runs (review r2
    # probe_midrun.py and probe_midrun_check.py): Go's exec.Cmd.Wait reports the
    # killed child's own exit -1 and its output, not ctx.Err().
    ("up-name-sigterm-midrun-exec", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-sigterm-midrun-fork", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    ("up-name-sigterm-mid-check", ["up", "-f", "ROOT/c1.yml", "--name", "c1", "--bwrap", "ROOT/bin/bwrap"]),
    # WSSIGNAL step 1 (tests/WSSIGNAL-PLAN.md): Go's Main installs one
    # process-wide signal.NotifyContext(SIGINT, SIGTERM), so a stop signal
    # during any client control call closes the connection and reports the
    # INFO `cancelled` line. These hold the reply until the signal has landed.
    ("cancel-folder-lease-sigterm", ["folder", "lease", "folder-123"]),
    ("cancel-up-control-sigterm", ["up", "-f", "project.yml"]),
    # Review F1: SIGTERM during the local `git rev-parse` of `up -source`, then
    # git exits 128. Go leaves the work unchecked but Main still reports the
    # error as the INFO `cancelled` line with after=<the git failure>, exit 128.
    ("cancel-probe-signal-then-refusal", ["up", "-source", "gitrepo", "-f", "project.yml"]),
    # WSSIGNAL step 2 (tests/WSSIGNAL-PLAN.md): the git and overlay client
    # routes relay through the same process-wide context; a stop signal during
    # their control calls reports the Go `cancelled` line with op=workspace.
    ("cancel-git-ls-sigterm", ["git", "ls"]),
    ("cancel-git-create-sigterm", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("cancel-overlay-ls-sigterm", ["overlay", "ls"]),
    ("cancel-overlay-create-sigterm", ["overlay", "create", "v", "ROOT/src", "--git-root", "ROOT/gits"]),
    # WSSIGNAL step 4 (tests/WSSIGNAL-PLAN.md): the local container commands
    # call `systemctl --user`; Go's workspaceUserTool waits for the child and
    # returns ctx.Err() after it exits, and Main reports the `cancelled` line.
    ("ps-cancel-sigterm", ["ps"]),
    ("down-cancel-sigterm", ["down", "c1"]),
    ("rm-cancel-sigterm", ["rm", "c1"]),
    ("logs-cancel-sigterm", ["logs", "c1"]),
]


def write_workspace_record(case_root, name, attachments, uid=None, unit=None, caches=None):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    record = {"name": name, "uid": os.getuid() if uid is None else uid,
              "unit": "overlayfs-workspace-" + name + ".service" if unit is None else unit,
              "attachments": attachments, "caches": [] if caches is None else caches}
    with open(os.path.join(directory, name + ".json"), "w", encoding="utf-8") as stream:
        json.dump(record, stream, indent=1)
        stream.write("\n")


def raw_record(text):
    """Write TEXT verbatim as the c1 record (encoding/json decode cases)."""
    def setup(case_root, root=None, repo=None):
        directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
        os.makedirs(directory, exist_ok=True)
        with open(os.path.join(directory, "c1.json"), "w", encoding="utf-8") as stream:
            stream.write(text)
    return setup


# The scripted user manager for `workspace logs` cases, matching the Go tests'
# fixture systemctl: units come from its units file, the exact argv of every
# call is appended to its log file. The recorder records both files' names in
# the disk snapshot and the call log in the observed result.
SYSTEMCTL_FIXTURE = """#!/bin/sh
units_file=@UNITS@
{
  for a in "$@"; do printf '<%s>' "$a"; done
  printf '\\n'
} >> @LOG@
verb=; rest=
for a in "$@"; do
  [ "$a" = "--user" ] && continue
  if [ -z "$verb" ]; then verb=$a; else rest=$a; fi
done
state=
while read -r u st; do
  if [ "$u" = "$rest" ]; then state=$st; fi
done < "$units_file"
if [ "$verb" = "stop" ]; then
  case $state in
  active|failed)
    tmp=$units_file.tmp
    while read -r u st; do
      if [ "$u" = "$rest" ]; then printf '%s inactive\\n' "$u"; else printf '%s %s\\n' "$u" "$st"; fi
    done < "$units_file" > "$tmp"
    mv "$tmp" "$units_file"
    ;;
  sticky) exit 0 ;;
  stop-fail) printf 'stop refused\\n' >&2; exit 1 ;;
  esac
  exit 0
fi
if [ "$verb" = "reset-failed" ]; then exit 0; fi
case $state in
active) printf 'ActiveState=active\\nSubState=running\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
activating) printf 'ActiveState=activating\\nSubState=start\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
deactivating) printf 'ActiveState=deactivating\\nSubState=stop\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
reloading) printf 'ActiveState=reloading\\nSubState=running\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
failed) printf 'ActiveState=failed\\nSubState=dead\\nMainPID=0\\nResult=exit-code\\nExecMainStatus=1\\nLoadState=loaded\\n' ;;
inactive) printf 'ActiveState=inactive\\nSubState=dead\\nMainPID=0\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
sticky|stop-fail) printf 'ActiveState=active\\nSubState=running\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
partial) printf 'ActiveState=active\\nLoadState=loaded\\n' ;;
noactive) printf 'LoadState=loaded\\n' ;;
error) printf 'unit query failed\\n' >&2; exit 1 ;;
error-notfound) printf 'LoadState=not-found\\n'; exit 1 ;;
empty) exit 0 ;;
*) printf 'LoadState=not-found\\n' ;;
esac
"""


def install_systemctl(case_root, units):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    units_path = os.path.join(bin_dir, "systemctl.units")
    log_path = os.path.join(bin_dir, "systemctl.log")
    with open(units_path, "w", encoding="utf-8") as stream:
        for unit, state in units:
            stream.write(unit + " " + state + "\n")
    script = SYSTEMCTL_FIXTURE.replace("@UNITS@", shlex.quote(units_path)).replace("@LOG@", shlex.quote(log_path))
    script_path = os.path.join(bin_dir, "systemctl")
    with open(script_path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(script_path, 0o755)


# The scripted manager of the WSSIGNAL local-container cases: it records its
# argv, and on the gated verb touches gate.seen and holds until the recorder
# has signalled the client and touched gate.go, then answers. Go's
# workspaceUserTool waits for this child to exit and only then returns
# ctx.Err() (workspace_unit.go:89-95); C++ must not kill it.
GATED_SYSTEMCTL_FIXTURE = """#!/bin/sh
{ for a in "$@"; do printf '<%s>' "$a"; done; printf '\n'; } >> @LOG@
verb=
for a in "$@"; do
  [ "$a" = "--user" ] && continue
  if [ -z "$verb" ]; then verb=$a; fi
done
if [ "$verb" = @GATE_VERB@ ]; then
  : > @SEEN@
  tries=0
  while [ ! -f @GO@ ]; do
    tries=$((tries + 1))
    if [ "$tries" -gt 1000 ]; then break; fi
    sleep 0.01
  done
fi
if [ "$verb" = "show" ]; then
  printf 'ActiveState=inactive\nSubState=dead\nMainPID=0\nResult=success\nExecMainStatus=0\nLoadState=loaded\n'
  exit 0
fi
exit 0
"""


def install_gated_systemctl(case_root, verb):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    script = GATED_SYSTEMCTL_FIXTURE.replace("@LOG@", shlex.quote(os.path.join(bin_dir, "systemctl.log")))
    script = script.replace("@GATE_VERB@", verb)
    script = script.replace("@SEEN@", shlex.quote(os.path.join(case_root, "gate.seen")))
    script = script.replace("@GO@", shlex.quote(os.path.join(case_root, "gate.go")))
    script_path = os.path.join(bin_dir, "systemctl")
    with open(script_path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(script_path, 0o755)


def gated_local_setup(verb, records=(), log=None, log_name="c1"):
    def setup(case_root, root, repo):
        install_gated_systemctl(case_root, verb)
        for entry in records:
            name, uid, unit = entry[0], entry[1], entry[2]
            attachments = entry[3] if len(entry) > 3 else []
            caches = entry[4] if len(entry) > 4 else None
            write_workspace_record(case_root, name, attachments, uid=uid, unit=unit, caches=caches)
        if log is not None:
            runtime = os.path.join(case_root, "run", "overlayfs-workspace")
            os.makedirs(runtime, exist_ok=True)
            with open(os.path.join(runtime, log_name + ".log"), "wb") as stream:
                stream.write(log)
    return setup


def setup_blocking_failing_git(case_root, root, repo):
    """A `git` stand-in that blocks on the first invocation (the stop signal
    lands there) and then FAILS, so the client refuses after a cancelled ctx."""
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    log = os.path.join(bin_dir, "git.log")
    seen = os.path.join(case_root, "gate.seen")
    go = os.path.join(case_root, "gate.go")
    once = os.path.join(case_root, "gate.once")
    script = f"""#!/bin/sh
{{ for a in "$@"; do printf '<%s>' "$a"; done; printf '\\n'; }} >> {shlex.quote(log)}
if [ ! -f {shlex.quote(once)} ]; then
  : > {shlex.quote(once)}
  : > {shlex.quote(seen)}
  tries=0
  while [ ! -f {shlex.quote(go)} ]; do
    tries=$((tries + 1))
    if [ "$tries" -gt 2000 ]; then break; fi
    sleep 0.01
  done
fi
echo "fatal: not a git repository" >&2
exit 128
"""
    path = os.path.join(bin_dir, "git")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(path, 0o755)


# The fake bwrap of `workspace run-container` cases: it writes each argument,
# the environment of the child (sorted) and the contents of the file it was
# handed (the run document) to its log, then exits with the case's status.
BWRAP_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  env | LC_ALL=C sort | sed 's/^/env: /'
  if [ -n "$1" ] && [ -f "$1" ]; then printf 'doc='; cat "$1"; else printf 'doc=<none>\\n'; fi
} > @LOG@
exit @EXIT@
"""

# The same fake bwrap, holding until the recorder touches @MARKER@ (the lease
# renewal cases): after 400 tenths of a second without the marker the sandbox
# gives up with exit 9 instead of hanging.
BWRAP_WAIT_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  env | LC_ALL=C sort | sed 's/^/env: /'
  if [ -n "$1" ] && [ -f "$1" ]; then printf 'doc='; cat "$1"; else printf 'doc=<none>\\n'; fi
} > @LOG@
tries=0
while [ ! -f @MARKER@ ]; do
  tries=$((tries + 1))
  if [ "$tries" -gt 400 ]; then exit 9; fi
  sleep 0.01
done
exit @EXIT@
"""

# The fake bwrap of the signal cases: it records its log, touches @START@ so
# the recorder knows the sandbox is running, and becomes a sleep (the exec
# makes SIGTERM to it close the inherited descriptors too).
BWRAP_SLEEP_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  env | LC_ALL=C sort | sed 's/^/env: /'
  if [ -n "$1" ] && [ -f "$1" ]; then printf 'doc='; cat "$1"; else printf 'doc=<none>\\n'; fi
} > @LOG@
: > @START@
exec /usr/bin/sleep @SLEEP@
"""

# The fake bwrap of rc-child-signaled: it terminates itself with SIGTERM, so
# the bridge's wait sees a signaled child and no bridge stop signal.
BWRAP_SIGNAL_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  env | LC_ALL=C sort | sed 's/^/env: /'
  if [ -n "$1" ] && [ -f "$1" ]; then printf 'doc='; cat "$1"; else printf 'doc=<none>\\n'; fi
} > @LOG@
kill -TERM $$
"""

# The fake bwrap of rc-renew-after-sigterm: it traps SIGTERM and stays alive
# for @SLEEP@ seconds, so a renewal thread that ignores the cancellation keeps
# sending lease requests while the child is still running.
BWRAP_TRAP_SLEEP_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  env | LC_ALL=C sort | sed 's/^/env: /'
  if [ -n "$1" ] && [ -f "$1" ]; then printf 'doc='; cat "$1"; else printf 'doc=<none>\\n'; fi
} > @LOG@
trap 'exit 0' TERM
: > @START@
sleep @SLEEP@
exit 0
"""


def install_bwrap(case_root, exit_code=0, wait_marker=None, sleep_seconds=None, start_marker=None,
                  signal_self=False, trap_sleep_seconds=None):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    log_path = os.path.join(bin_dir, "bwrap.log")
    if trap_sleep_seconds is not None:
        script = BWRAP_TRAP_SLEEP_FIXTURE.replace("@START@", shlex.quote(start_marker or ""))
        script = script.replace("@SLEEP@", str(trap_sleep_seconds))
    elif signal_self:
        script = BWRAP_SIGNAL_FIXTURE
    elif sleep_seconds is not None:
        script = BWRAP_SLEEP_FIXTURE.replace("@START@", shlex.quote(start_marker or "")).replace(
            "@SLEEP@", str(sleep_seconds))
    elif wait_marker is not None:
        script = BWRAP_WAIT_FIXTURE.replace("@MARKER@", shlex.quote(wait_marker))
    else:
        script = BWRAP_FIXTURE
    script = script.replace("@LOG@", shlex.quote(log_path)).replace("@EXIT@", str(exit_code))
    script_path = os.path.join(bin_dir, "bwrap")
    with open(script_path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(script_path, 0o755)


def write_rc_record(case_root, uid=None, native=None, attachments=None, caches=None, control_socket=None):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    record = {"name": "c1", "uid": os.getuid() if uid is None else uid,
              "unit": "overlayfs-workspace-c1.service",
              "attachments": [] if attachments is None else attachments,
              "caches": [] if caches is None else caches}
    if native is not None:
        record["native"] = native
    if control_socket is not None:
        record["control_socket"] = control_socket
    with open(os.path.join(directory, "c1.json"), "w", encoding="utf-8") as stream:
        json.dump(record, stream, indent=1)
        stream.write("\n")


def rc_setup(has_record=True, uid=None, native=None, attachments=None, caches=None, go_marker=True,
             bwrap_exit=0, control_socket=None, wait_marker=False, go_fifo=False, sleep_seconds=None,
             start_marker=False, signal_self=False, extra=None, trap_sleep_seconds=None):
    def setup(case_root, root, repo):
        marker_path = os.path.join(case_root, "tmp", "renewed") if wait_marker else None
        start_path = os.path.join(case_root, "tmp", "started") if start_marker else None
        install_bwrap(case_root, bwrap_exit, marker_path, sleep_seconds=sleep_seconds,
                      start_marker=start_path, signal_self=signal_self,
                      trap_sleep_seconds=trap_sleep_seconds)
        if has_record:
            write_rc_record(case_root, uid=uid, native=native, attachments=attachments,
                            caches=caches, control_socket=control_socket)
        if go_marker:
            runtime = os.path.join(case_root, "run", "overlayfs-workspace")
            os.makedirs(runtime, exist_ok=True)
            marker = os.path.join(runtime, "c1.go")
            if go_fifo:
                os.mkfifo(marker, 0o600)
            else:
                with open(marker, "w", encoding="utf-8") as stream:
                    stream.write("go\n")
        if extra is not None:
            extra(case_root)
    return setup


def rc_ready_fail_setup(case_root, root, repo):
    rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT)(case_root, root, repo)
    os.makedirs(os.path.join(case_root, "run", "overlayfs-workspace", "c1.ready"))
    # A silent child: the ready write fails right after Start, so nothing the
    # sandbox does before the bridge kills it may enter the golden.
    with open(os.path.join(case_root, "bin", "bwrap"), "w", encoding="utf-8") as stream:
        stream.write("#!/bin/sh\nexec /usr/bin/sleep 2\n")
    os.chmod(os.path.join(case_root, "bin", "bwrap"), 0o755)


def rc_yml_fail_setup(case_root, root, repo):
    rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT)(case_root, root, repo)
    os.makedirs(os.path.join(case_root, "run", "overlayfs-workspace", "c1.yml"))


def rc_record_invalid_setup(case_root, root, repo):
    rc_setup(has_record=False, go_marker=False)(case_root, root, repo)
    raw_record('{"uid":')(case_root)


def rc_yml_fifo_setup(case_root, root, repo):
    rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT)(case_root, root, repo)
    # A silent child: the stop is already pending when it starts, so the bridge
    # sends it SIGTERM right after READY; nothing it writes may enter the golden.
    with open(os.path.join(case_root, "bin", "bwrap"), "w", encoding="utf-8") as stream:
        stream.write("#!/bin/sh\nexec /usr/bin/sleep 2\n")
    os.chmod(os.path.join(case_root, "bin", "bwrap"), 0o755)
    os.mkfifo(os.path.join(case_root, "run", "overlayfs-workspace", "c1.yml"), 0o600)


def rc_dup_chdir_setup(case_root, root, repo):
    rc_setup(has_record=False)(case_root, root, repo)
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    attachments = [{"git": "a", "target": "/a", "folder": "fa"},
                   {"git": "b", "target": "/b", "folder": "fb"}]
    native = '{"options":[{"chdir":["/a"],"chdir":["/b"]}],"options":[{"chdir":["/a"],"chdir":["/b"]}]}'
    text = ('{"name": "c1", "uid": %d, "unit": "overlayfs-workspace-c1.service", "attachments": %s, '
            '"caches": [], "native": %s}\n' % (os.getuid(), json.dumps(attachments), native))
    with open(os.path.join(directory, "c1.json"), "w", encoding="utf-8") as stream:
        stream.write(text)


def rc_runtime_blocked_setup(case_root, root, repo):
    rc_setup(attachments=[], go_marker=False)(case_root, root, repo)
    make_file(case_root, "run")


def rc_state_blocked_setup(case_root, root, repo):
    rc_setup(has_record=False, go_marker=False)(case_root, root, repo)
    make_file(case_root, "state")


RC_NATIVE = {"options": [{"ro-bind": ["/usr", "/usr"]}, {"chdir": ["/work"]}]}
RC_ATTACHMENT = [{"git": "p", "target": "/work", "folder": "folder-1"}]
RC_FOLDER_LS = json.dumps({"folders": [{
    "id": "folder-1", "mount": "/mnt/upper",
    "lease": {"pid": "@PEER_PID@", "live": True},
    "repo": "/srv/canon/repo.git", "repo_mount": "/mnt/repo",
    "git_store": {"source": "/srv/canon", "target": "/git-store"}}]})


def rc_script():
    return [
        {"prefix": ["folder", "-op", "lease"],
         "stdout": json.dumps({"lease": {"idle_seconds": 0}})},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
        {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
    ]


def rc_control_setup(case_root, root, repo):
    rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT,
             control_socket=os.path.join(root, "rc-control-socket.sock"))(case_root, root, repo)


def rc_view(fid, mount, lease=None, repo=None, repo_mount=None, git_store=None):
    view = {"id": fid, "mount": mount,
            "lease": {"pid": "@PEER_PID@", "live": True} if lease is None else lease}
    if repo is not None:
        view["repo"] = repo
    if repo_mount is not None:
        view["repo_mount"] = repo_mount
    if git_store is not None:
        view["git_store"] = git_store
    return view


def rc_views_script(views, ls_stdout=None, unlease_stdout=""):
    return [
        {"prefix": ["folder", "-op", "lease"],
         "stdout": json.dumps({"lease": {"idle_seconds": 0}})},
        {"argv": ["folder", "-op", "ls", "-json"],
         "stdout": json.dumps({"folders": views}) if ls_stdout is None else ls_stdout},
        {"prefix": ["folder", "-op", "unlease"], "stdout": unlease_stdout},
    ]


RC_STORE = {"source": "/srv/canon", "target": "/git-store"}
RC_CACHE = [{"cache": "k", "target": "/c"}]


def rc_cache_socket(case_root, inode_delta=0):
    path = os.path.join(case_root, "cache.sock")
    sock = socket.socket(socket.AF_UNIX)
    sock.bind(path)
    sock.close()
    st = os.stat(path)
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "caches")
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, "k.json"), "w", encoding="utf-8") as stream:
        json.dump({"name": "k", "socket": path, "inode": [st.st_dev, st.st_ino + inode_delta]}, stream)
        stream.write("\n")


def rc_cache_setup(inode_delta=0):
    def setup(case_root, root, repo):
        socket_path = os.path.join(case_root, "cache.sock")
        rc_setup(native={"options": [{"proc": ["/proc"]}]}, attachments=[],
                 caches=[{"cache": "k", "target": "/c", "socket": socket_path}])(case_root, root, repo)
        rc_cache_socket(case_root, inode_delta)
    return setup


def logs_setup(units=(), records=(), log=None, log_name="c1", extra=None):
    def setup(case_root, root, repo):
        install_systemctl(case_root, units)
        for entry in records:
            name, uid, unit = entry[0], entry[1], entry[2]
            attachments = entry[3] if len(entry) > 3 else []
            caches = entry[4] if len(entry) > 4 else None
            write_workspace_record(case_root, name, attachments, uid=uid, unit=unit, caches=caches)
        if log is not None:
            runtime = os.path.join(case_root, "run", "overlayfs-workspace")
            os.makedirs(runtime, exist_ok=True)
            with open(os.path.join(runtime, log_name + ".log"), "wb") as stream:
                stream.write(log)
        if extra is not None:
            extra(case_root)
    return setup


def rm_attachment(git="p", folder="folder-1", target="/work"):
    return {"git": git, "target": target, "folder": folder}


def write_rm_record(case_root, name, attachments, uid=None, unit=None):
    write_workspace_record(case_root, name, attachments, uid=uid, unit=unit)


def rm_setup(units=(), records=(), extra=None):
    def setup(case_root, root, repo):
        install_systemctl(case_root, units)
        for name, attachments, uid, unit in records:
            write_rm_record(case_root, name, attachments, uid=uid, unit=unit)
        if extra is not None:
            extra(case_root)
    return setup


_MISSING = object()


def rm_folder(fid, project="p", shadow=_MISSING, lease=None, changes=_MISSING):
    entry = {"id": fid, "mount": "/mnt", "project": project}
    if shadow is not _MISSING:
        entry["shadow"] = shadow
    if lease is not None:
        entry["lease"] = lease
    if changes is not _MISSING:
        entry["changes"] = changes
    return entry


def rm_folders(*entries):
    return json.dumps({"folders": list(entries)})


def rm_ls(reply="{\"folders\":[]}"):
    return {"argv": ["folder", "-op", "ls", "-json"], "stdout": reply}


def rm_release(folder, **rule):
    return {"argv": ["folder", "-op", "release", "-id", folder], **rule}


def make_dir(case_root, name):
    os.makedirs(os.path.join(case_root, name), exist_ok=True)


def make_file(case_root, name):
    with open(os.path.join(case_root, name), "w", encoding="utf-8") as stream:
        stream.write("x")


def set_mtime(path, sec, nsec=0, follow_symlinks=True):
    stamp = sec * 1_000_000_000 + nsec
    os.utime(path, ns=(stamp, stamp), follow_symlinks=follow_symlinks)


def write_fixture_file(path, content, mode, sec, nsec=0):
    with open(path, "wb") as stream:
        stream.write(content)
    os.chmod(path, mode)
    set_mtime(path, sec, nsec)


def setup_overlay_mini(case_root, root, repo):
    src = os.path.join(case_root, "src")
    os.makedirs(src, exist_ok=True)
    write_fixture_file(os.path.join(src, "mini.txt"), b"m", 0o644, 1700000000)
    os.chmod(src, 0o755)
    set_mtime(src, 1700000000)


def setup_overlay_tree(case_root, root, repo):
    src = os.path.join(case_root, "src")
    sub = os.path.join(src, "sub")
    emptydir = os.path.join(src, "emptydir")
    os.makedirs(sub, exist_ok=True)
    os.makedirs(emptydir, exist_ok=True)
    long_name = "n" * 105
    write_fixture_file(os.path.join(src, "alpha.txt"), b"alpha\n", 0o644, 1700000001, 0)
    write_fixture_file(os.path.join(src, "bin.dat"), b"B" * 600, 0o755, 1700000003, 1)
    write_fixture_file(os.path.join(src, "empty"), b"", 0o600, 1700000002, 500000000)
    write_fixture_file(os.path.join(sub, "deep.txt"), b"deep\n", 0o640, 1700000005, 999999999)
    write_fixture_file(os.path.join(sub, long_name), b"long\n", 0o600, 1700000007, 42)
    link = os.path.join(src, "link")
    os.symlink("alpha.txt", link)
    set_mtime(link, 1700000008, 123, follow_symlinks=False)
    longlink = os.path.join(src, "longlink")
    os.symlink("t" * 110, longlink)
    set_mtime(longlink, 1700000009, 0, follow_symlinks=False)
    for directory, mode, sec, nsec in ((emptydir, 0o700, 1700000006, 0),
                                       (sub, 0o750, 1700000004, 0),
                                       (src, 0o755, 1700000100, 123456789)):
        os.chmod(directory, mode)
        set_mtime(directory, sec, nsec)


def setup_overlay_fifo(case_root, root, repo):
    setup_overlay_mini(case_root, root, repo)
    os.mkfifo(os.path.join(case_root, "src", "a-fifo"))


def setup_overlay_socket(case_root, root, repo):
    setup_overlay_mini(case_root, root, repo)
    sock = socket.socket(socket.AF_UNIX)
    sock.bind(os.path.join(case_root, "src", "sock"))
    sock.close()


def overlay_script(project, kinds=(), folders='{"folders":[]}', down=None):
    script = [{"argv": ["project"], "stdout": project}]
    for name, kind in kinds:
        script.append({"argv": ["project", "-project", name],
                       "stdout": "" if kind is None else "kind=" + kind + "\n"})
    if folders is not None:
        script.append({"argv": ["folder", "-op", "ls", "-json"], "stdout": folders})
    if down is not None:
        script.append(down)
    return script


def setup_records(*records):
    def setup(case_root, root, repo):
        for name, git, folder in records:
            write_workspace_record(case_root, name, [{"git": git, "target": "/a", "folder": folder}])
    return setup


def folders_json(*folders):
    return json.dumps({"folders": [{"id": fid, "project": project} for fid, project in folders]})


def setup_ps_name_field(case_root):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, "filediff.json"), "w", encoding="utf-8") as stream:
        json.dump({"name": "shown", "uid": os.getuid(), "unit": "overlayfs-workspace-alpha.service",
                   "attachments": [], "caches": []}, stream, indent=1)
        stream.write("\n")


HELD_FDS = []


def hold_record_lock(name="c1"):
    def extra(case_root):
        path = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", name + ".lock")
        fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        HELD_FDS.append(fd)
    return extra


def folder_ls(folders):
    return [{"argv": ["folder", "-op", "ls", "-json"], "stdout": json.dumps({"folders": folders})}]


# --- `workspace up -name` stand-ins and setups (tests/WSCLIUP-PLAN.md) ------

UP_CONTAINER = (
    "options:\n"
    "  - ro-bind: [/usr, /usr]\n"
    "  - chdir: [/work]\n"
    "gits:\n"
    "  - name: p\n"
    "    target: /work\n"
    "command: [/bin/true]\n"
)
UP_TWO_GITS = (
    "gits:\n"
    "  - name: p\n"
    "    target: /a\n"
    "  - name: q\n"
    "    target: /b\n"
    "command: [/bin/true]\n"
)
UP_OVERLAY_CONTAINER = (
    "overlays:\n"
    "  - name: o\n"
    "    target: /o\n"
    "command: [/bin/true]\n"
)

# The fake bwrap of up-name cases: it appends its argv and the `--check`
# document text to bin/bwrap.log, prints the case's message on stderr and
# exits with the case's status. No real bwrap runs.
BWRAP_UP_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
  if [ "$1" = "--check" ] && [ -f "$2" ]; then printf 'doc='; cat "$2"; fi
} >> @LOG@
if [ "$1" = "--check" ]; then
  printf '%s' @MESSAGE@ >&2
  exit @CHECK_EXIT@
fi
exit 0
"""

# The fake systemd-run of the up-name unit-start cases: it appends its argv to
# bin/systemd-run.log, may set the scripted manager's unit state in
# bin/systemctl.units, may start the bridge stand-in (writes NAME.ready and
# opens NAME.go for reading), prints its message on stderr and exits with the
# case's status. No real systemd-run, unit or container runs.
SYSTEMD_RUN_FIXTURE = """#!/bin/sh
{
  for a in "$@"; do printf 'argv=<%s>\\n' "$a"; done
} >> @LOG@
unit=; log=
for a in "$@"; do
  case "$a" in
  --unit=*) unit=${a#--unit=} ;;
  StandardOutput=append:*) log=${a#StandardOutput=append:} ;;
  esac
done
@ACTIONS@
printf '%s' @MESSAGE@ >&2
exit @EXIT@
"""

# The bridge stand-in's reader: opens NAME.go non-blocking (so up's write end
# opens), marks itself open, and reads until "go\n" or the fifo disappears.
SYSTEMD_RUN_READER = """import os,sys,time
fifo,opened=sys.argv[1],sys.argv[2]
fd=os.open(fifo,os.O_RDONLY|os.O_NONBLOCK)
open(opened,"w").close()
data=b""
end=time.time()+5
while time.time()<end:
    try:
        chunk=os.read(fd,64)
    except BlockingIOError:
        chunk=b""
    if chunk:
        data+=chunk
        if data.startswith(b"go\\n"):
            break
    if not os.path.exists(fifo):
        break
    time.sleep(0.005)
os.close(fd)
"""


def install_up_bwrap(case_root, check_exit=0, message=""):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    script = BWRAP_UP_FIXTURE.replace("@LOG@", shlex.quote(os.path.join(bin_dir, "bwrap.log")))
    script = script.replace("@MESSAGE@", shlex.quote(message)).replace("@CHECK_EXIT@", str(check_exit))
    path = os.path.join(bin_dir, "bwrap")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(path, 0o755)


# The scripted manager of the cancellation cases: the first two `show` calls
# answer inactive then active; the third (the loop the signal interrupts) sends
# SIGTERM to the calling up and sleeps until Go/C++ kills it; every later show
# reports failed. The count is kept in bin/show.count.
CANCEL_SYSTEMCTL_FIXTURE = """#!/bin/sh
{ for a in "$@"; do printf '<%s>' "$a"; done; printf '\\n'; } >> @LOG@
verb=
for a in "$@"; do
  [ "$a" = "--user" ] && continue
  if [ -z "$verb" ]; then verb=$a; fi
done
if [ "$verb" = "show" ]; then
  count_file=@COUNT@
  n=0
  [ -f "$count_file" ] && n=$(cat "$count_file")
  n=$((n + 1))
  echo "$n" > "$count_file"
  case $n in
  1) printf 'ActiveState=inactive\\nSubState=dead\\nMainPID=0\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
  2) printf 'ActiveState=active\\nSubState=running\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
  3) kill -TERM "$PPID"; sleep 5; printf 'ActiveState=active\\nSubState=running\\nMainPID=4242\\nResult=success\\nExecMainStatus=0\\nLoadState=loaded\\n' ;;
  *) printf 'ActiveState=failed\\nSubState=dead\\nMainPID=0\\nResult=exit-code\\nExecMainStatus=1\\nLoadState=loaded\\n' ;;
  esac
  exit 0
fi
exit 0
"""


def install_cancel_systemctl(case_root):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    script = CANCEL_SYSTEMCTL_FIXTURE.replace("@LOG@", shlex.quote(os.path.join(bin_dir, "systemctl.log")))
    script = script.replace("@COUNT@", shlex.quote(os.path.join(bin_dir, "show.count")))
    path = os.path.join(bin_dir, "systemctl")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(path, 0o755)


# The fake systemd-run of the mid-run cancel cases (review r2 probe_midrun.py):
# it prints partial output and touches run-started, then sleeps so the stop
# signal kills it while it still runs.  With execs=True the sleep replaces the
# shell, closing the output pipe with the killed child; otherwise the shell's
# sleep grandchild holds the pipe open after the shell dies.
def install_midrun_systemd_run(case_root, execs):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    log = os.path.join(bin_dir, "systemd-run.log")
    marker = os.path.join(case_root, "run-started")
    body = ("#!/bin/sh\n"
            "echo started >> " + shlex.quote(log) + "\n"
            "echo partial-output\n"
            ": > " + shlex.quote(marker) + "\n"
            + ("exec sleep 2\n" if execs else
               "sleep 2\necho after-sleep >> " + shlex.quote(log) + "\nexit 0\n"))
    path = os.path.join(bin_dir, "systemd-run")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(body)
    os.chmod(path, 0o755)


# The fake bwrap --check of the mid-run cancel case (probe_midrun_check.py).
def install_midrun_bwrap_check(case_root):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    marker = os.path.join(case_root, "check-started")
    body = ("#!/bin/sh\n"
            "echo check-partial\n"
            ": > " + shlex.quote(marker) + "\n"
            "exec sleep 2\n")
    path = os.path.join(bin_dir, "bwrap")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(body)
    os.chmod(path, 0o755)


def install_systemd_run_standin(case_root, state=None, exit_code=1,
                                message="up fixture: systemd-run must not run in this slice\n",
                                bridge=False):
    bin_dir = os.path.join(case_root, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    units = os.path.join(bin_dir, "systemctl.units")
    actions = []
    if state is not None:
        actions.append(
            "tmp=" + shlex.quote(units) + ".tmp\n"
            "while read -r u st; do\n"
            "  if [ \"$u\" = \"$unit\" ]; then printf '%s %s\\n' \"$u\" " + shlex.quote(state) + ";"
            " else printf '%s %s\\n' \"$u\" \"$st\"; fi\n"
            "done < " + shlex.quote(units) + " > \"$tmp\" 2>/dev/null\n"
            "mv \"$tmp\" " + shlex.quote(units) + " 2>/dev/null || true\n")
    if bridge:
        opened = os.path.join(bin_dir, "opened")
        ready_line = "" if bridge == "reader" else "printf '4242\\n' > \"$runtime/$name.ready\"\n"
        actions.append(
            "runtime=$(dirname \"$log\")\n"
            "name=$(basename \"$log\" .log)\n"
            + ready_line +
            "python3 -c " + shlex.quote(SYSTEMD_RUN_READER) + " \"$runtime/$name.go\" " + shlex.quote(opened) +
            " </dev/null >/dev/null 2>&1 &\n"
            "tries=0\n"
            "while [ ! -f " + shlex.quote(opened) + " ] && [ \"$tries\" -lt 400 ]; do tries=$((tries + 1)); sleep 0.005; done\n"
            "rm -f " + shlex.quote(opened) + "\n")
    script = SYSTEMD_RUN_FIXTURE.replace("@LOG@", shlex.quote(os.path.join(bin_dir, "systemd-run.log")))
    script = script.replace("@ACTIONS@", "".join(actions))
    script = script.replace("@MESSAGE@", shlex.quote(message))
    script = script.replace("@EXIT@", str(exit_code))
    path = os.path.join(bin_dir, "systemd-run")
    with open(path, "w", encoding="utf-8") as stream:
        stream.write(script)
    os.chmod(path, 0o755)


def up_folder_id(name, git, uid=None):
    """workspaceFolderID (workspace.go:234-237) as the Go oracle computes it."""
    caller = os.getuid() if uid is None else uid
    return "w" + hashlib.sha256(f"{caller}\x00{name}\x00{git}".encode()).hexdigest()[:20]


def write_up_record(case_root, uid=None, native=None, attachments=()):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    record = {"name": "c1", "uid": os.getuid() if uid is None else uid,
              "unit": "overlayfs-workspace-c1.service"}
    if native is not None:
        record["native"] = native
    record["attachments"] = list(attachments)
    record["caches"] = []
    with open(os.path.join(directory, "c1.json"), "w", encoding="utf-8") as stream:
        json.dump(record, stream, indent=1)
        stream.write("\n")


def make_unix_socket(path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    sock = socket.socket(socket.AF_UNIX)
    sock.bind(path)
    sock.close()


def write_cache_record(case_root, name, socket_path, inode=None):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "caches")
    os.makedirs(directory, exist_ok=True)
    if inode is None:
        st = os.stat(socket_path)
        inode = [st.st_dev, st.st_ino]
    record = {"name": name, "socket": socket_path, "inode": inode}
    with open(os.path.join(directory, name + ".json"), "w", encoding="utf-8") as stream:
        stream.write(json.dumps(record, separators=(",", ":")) + "\n")


def write_up_cache_record(case_root, text):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "caches")
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, "redis.json"), "w", encoding="utf-8") as stream:
        stream.write(text)


UP_CACHE_CONTAINER = UP_CONTAINER + "caches:\n  - name: redis\n    target: /run/redis.sock\n"


def up_setup(container=UP_CONTAINER, units=(), old_record=None, check_exit=0, message="", extra=None,
             systemd_run=None, install_systemd_run=True):
    def setup(case_root, root, repo):
        install_systemctl(case_root, units)
        install_up_bwrap(case_root, check_exit, message)
        if install_systemd_run:
            if isinstance(systemd_run, dict):
                install_systemd_run_standin(case_root, state=systemd_run.get("state"),
                                            exit_code=systemd_run.get("exit", 0),
                                            message=systemd_run.get("message", ""),
                                            bridge=systemd_run.get("bridge", False))
            else:
                install_systemd_run_standin(case_root)
        if container is not None:
            with open(os.path.join(case_root, "c1.yml"), "w", encoding="utf-8") as stream:
                stream.write(container)
        if old_record is not None:
            write_up_record(case_root, **old_record)
        if extra is not None:
            extra(case_root)
    return setup


def up_lock_busy(case_root):
    os.makedirs(os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces"), exist_ok=True)
    hold_record_lock("c1")(case_root)


def up_ls_fails_script():
    return [{"prefix": ["folder", "-op", "ls"], "exit": 2, "stdout": "boom\n"}]


def up_create_refused_script():
    return [
        {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
        {"prefix": ["folder", "-op", "create"], "exit": 3, "error": "no such project", "request": "r1"},
    ]


def up_cache_record_setup(text, container=UP_CACHE_CONTAINER, check_exit=0, message=""):
    def extra(case_root):
        write_up_cache_record(case_root, text)
    return up_setup(container=container, check_exit=check_exit, message=message, extra=extra)


def up_cache_socket_setup(container=UP_CACHE_CONTAINER, check_exit=0, message=""):
    def extra(case_root):
        sock = os.path.join(case_root, "cache.sock")
        make_unix_socket(sock)
        write_cache_record(case_root, "redis", sock)
    return up_setup(container=container, check_exit=check_exit, message=message, extra=extra)


def up_cache_control_setup(case_name):
    def setup(case_root, root, repo):
        def extra(local_root):
            # The recorder listener binds root/<case-name>.sock before setup runs.
            sock = os.path.join(root, case_name + ".sock")
            write_cache_record(case_root, "redis", sock)
        up_setup(container=UP_CACHE_CONTAINER, extra=extra)(case_root, root, repo)
    return setup

CASE_CONFIG = {
    "git-create-dir-file": {"setup": lambda c, r, p: make_file(c, "plainfile")},
    "git-create-missing-root": {"env": {"WORKSPACE_GIT_ROOT": None}},
    "git-create-empty-root": {"env": {"WORKSPACE_GIT_ROOT": "ROOT/gits"}},
    "git-rm-name-49": {"script": [{"argv": ["project"], "stdout": ""}]},
    "git-ls-basic": {"script": [
        {"argv": ["project"], "stdout": "volb\nvola\nvolc\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "vola"), ("folder-2", "vola"))},
    ]},
    "git-ls-trim": {"script": [
        {"argv": ["project"], "stdout": "  vola  \n\n\tvolb\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-ls-empty": {"script": [
        {"argv": ["project"], "stdout": ""},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-ls-project-fails": {"script": [{"argv": ["project"], "exit": 1, "stdout": "boom\n"}]},
    "git-ls-project-refused": {"script": [{"argv": ["project"], "exit": 3, "error": "nope", "request": "r1"}]},
    "git-ls-folder-no-json": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": ""},
    ]},
    "git-ls-folder-bad-json": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": "{"},
    ]},
    "git-ls-folder-fails": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "exit": 2, "stdout": "bad\n"},
    ]},
    "git-ls-root-flag": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-rm-absent": {"script": [{"argv": ["project"], "stdout": "volb\n"}]},
    "git-rm-referenced-container": {
        "setup": setup_records(("c1", "vola", "folder-123")),
        "script": [
            {"argv": ["project"], "stdout": "vola\nvolb\n"},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-123", "vola"))},
        ]},
    "git-rm-referenced-nocontainer": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-123", "vola"))},
    ]},
    "git-rm-referenced-two": {
        "setup": setup_records(("c2", "vola", "folder-2"), ("c1", "vola", "folder-1")),
        "script": [
            {"argv": ["project"], "stdout": "vola\n"},
            {"argv": ["folder", "-op", "ls", "-json"],
             "stdout": folders_json(("folder-2", "vola"), ("folder-1", "vola"))},
        ]},
    "git-rm-state-invalid": {
        "setup": lambda c, r, p: (write_workspace_record(c, "c9", []),
                                  open(os.path.join(c, "state", "overlayfs-pipeline", "workspaces", "c9.json"), "w").write("{bad")),
        "script": [
            {"argv": ["project"], "stdout": "vola\n"},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "vola"))},
        ]},
    "git-rm-other-project": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "other"))},
        {"argv": ["down", "-project", "vola", "-purge"], "stdout": "project vola is purged\n"},
    ]},
    "git-rm-remove": {"script": [
        {"argv": ["project"], "stdout": "vola\nvolb\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"],
         "stdout": "project vola is purged: 2 snapshots released, canonical repository deleted\n"},
    ]},
    "git-rm-down-fails": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"], "exit": 1, "stdout": "cannot purge\n"},
    ]},
    "git-rm-down-refused": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"], "exit": 2, "error": "busy", "request": "r2"},
    ]},
    "git-create-ok-env": {"env": {"WORKSPACE_GIT_ROOT": "ROOT/gits"}, "script": [{"prefix": ["up"], "exit": 0}]},
    "git-create-dot-dir": {"cwd": "gitrepo", "script": [{"prefix": ["up"], "exit": 0}]},
    "git-create-up-fails": {"script": [{"prefix": ["up"], "exit": 7, "stdout": "up says no\n"}]},
    "git-create-up-refused": {"script": [{"prefix": ["up"], "exit": 3, "error": "bad project", "request": "r3"}]},
    "git-create-not-repo": {"setup": lambda c, r, p: make_dir(c, "plain"), "script": []},
    "git-create-runtime-blocked": {"setup": lambda c, r, p: make_file(c, "run"), "script": []},
    "overlay-rm-name-49-absent": {"script": [{"argv": ["project"], "stdout": ""}]},
    "overlay-rm-absent": {"script": [{"argv": ["project"], "stdout": "volb\n"}]},
    "overlay-rm-git-kind": {"script": overlay_script("vola\n", (("vola", "git"),), folders=None)},
    "overlay-rm-referenced-container": {
        "setup": setup_records(("c1", "vola", "folder-123")),
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 folders_json(("folder-123", "vola")))},
    "overlay-rm-referenced-nocontainer": {
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 folders_json(("folder-123", "vola")))},
    "overlay-rm-referenced-two": {
        "setup": setup_records(("c2", "vola", "folder-2"), ("c1", "vola", "folder-1")),
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 folders_json(("folder-2", "vola"), ("folder-1", "vola")))},
    "overlay-rm-state-invalid": {
        "setup": lambda c, r, p: (write_workspace_record(c, "c9", []),
                                  open(os.path.join(c, "state", "overlayfs-pipeline", "workspaces", "c9.json"), "w").write("{bad")),
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 folders_json(("folder-1", "vola")))},
    "overlay-rm-other-project": {
        "script": overlay_script("vola\n", (("vola", "overlay"),), folders_json(("folder-1", "other")),
                                 down={"argv": ["down", "-project", "vola", "-purge"],
                                       "stdout": "project vola is purged\n"})},
    "overlay-rm-remove": {
        "script": overlay_script("vola\nvolb\n", (("vola", "overlay"), ("volb", "git")),
                                 down={"argv": ["down", "-project", "vola", "-purge"],
                                       "stdout": "project vola is purged: 2 snapshots released, base tar deleted\n"})},
    "overlay-rm-down-fails": {
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 down={"argv": ["down", "-project", "vola", "-purge"], "exit": 1,
                                       "stdout": "cannot purge\n"})},
    "overlay-rm-down-refused": {
        "script": overlay_script("vola\n", (("vola", "overlay"),),
                                 down={"argv": ["down", "-project", "vola", "-purge"], "exit": 2,
                                       "error": "project vola belongs to uid 1000, not to the caller 4242",
                                       "request": "r2"})},
    "overlay-create-missing-root": {"env": {"WORKSPACE_GIT_ROOT": None}},
    "overlay-create-dir-file": {"setup": lambda c, r, p: make_file(c, "plainfile")},
    "overlay-create-runtime-blocked": {"setup": lambda c, r, p: (setup_overlay_mini(c, r, p), make_file(c, "run"))},
    "overlay-create-tmp-missing": {"env": {"TMPDIR": "ROOT/no-tmp"}, "setup": setup_overlay_mini},
    "overlay-create-fifo": {"setup": setup_overlay_fifo},
    "overlay-create-socket": {"setup": setup_overlay_socket},
    "overlay-create-ok": {"setup": setup_overlay_tree,
                          "script": [{"prefix": ["up"], "exit": 0, "stdout": "project v is up\n"}]},
    "overlay-create-ok-equals": {"setup": setup_overlay_mini},
    "overlay-create-root-first": {"setup": setup_overlay_mini},
    "overlay-create-relative": {"setup": setup_overlay_mini, "cwd": "case"},
    "overlay-create-name-48": {"setup": setup_overlay_mini},
    "overlay-create-up-fails": {"setup": setup_overlay_mini,
                                "script": [{"prefix": ["up"], "exit": 7, "stdout": "up says no\n"}]},
    "overlay-create-up-refused": {"setup": setup_overlay_mini,
                                  "script": [{"prefix": ["up"], "exit": 3, "error": "bad project", "request": "r3"}]},
    "overlay-ls-basic": {"script": overlay_script(
        "zvol\navol\ngvol\n", (("zvol", "overlay"), ("avol", "overlay"), ("gvol", "git")),
        folders_json(("folder-2", "avol"), ("folder-1", "avol"), ("folder-3", "zvol")))},
    "overlay-ls-empty": {"script": overlay_script("")},
    "overlay-ls-trim": {"script": overlay_script(
        "  vola  \n\n\tvolb\n", (("vola", "overlay"), ("volb", "overlay")))},
    "overlay-ls-kind-error": {"script": [
        {"argv": ["project"], "stdout": "vola\nvolb\n"},
        {"argv": ["project", "-project", "vola"], "exit": 1, "stdout": "boom\n"},
        {"argv": ["project", "-project", "volb"], "stdout": "kind=overlay\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "overlay-ls-project-fails": {"script": [{"argv": ["project"], "exit": 1, "stdout": "boom\n"}]},
    "overlay-ls-project-refused": {"script": [{"argv": ["project"], "exit": 3, "error": "nope", "request": "r1"}]},
    "overlay-ls-folder-fails": {"script": [
        {"argv": ["project"], "stdout": ""},
        {"argv": ["folder", "-op", "ls", "-json"], "exit": 2, "stdout": "bad\n"},
    ]},
    "overlay-ls-folder-bad-json": {"script": [
        {"argv": ["project"], "stdout": ""},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": "{"},
    ]},
    "down-absent": {"setup": logs_setup(records=[])},
    "down-bad-name": {"setup": logs_setup(records=[])},
    "down-name-slash": {"setup": logs_setup(records=[])},
    "down-record-invalid": {"setup": logs_setup(
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        extra=lambda case_root: open(
            os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "c1.json"), "w",
            encoding="utf-8").write("{\"uid\":\"x\"}"))},
    "down-record-dir": {"setup": logs_setup(
        records=[],
        extra=lambda case_root: make_dir(case_root, "state/overlayfs-pipeline/workspaces/c1.json"))},
    "down-record-empty": {"setup": logs_setup(records=[], extra=raw_record(""))},
    "down-record-truncated": {"setup": logs_setup(records=[], extra=raw_record('{"name": "c1"'))},
    "down-record-garbage": {"setup": logs_setup(records=[], extra=raw_record("{not-json"))},
    "down-record-wrong-type": {"setup": logs_setup(records=[], extra=raw_record('{"uid":1.5}'))},
    "down-state-blocked": {"setup": lambda case_root, root, repo: make_file(case_root, "state")},
    "down-home-missing": {"env": {"XDG_STATE_HOME": None, "HOME": None}},
    "down-active": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "active")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"kind": "git", "git": "p", "target": "/work", "folder": "folder-1"},
                       {"kind": "overlay", "git": "q", "target": "/over", "folder": "folder-2"}])]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"], "stdout": json.dumps({"folders": [
            {"id": "folder-1", "project": "p", "mount": "/m", "lease": {"pid": 1, "live": False}},
            {"id": "folder-2", "project": "q", "mount": "/m2", "lease": None}]})}]},
    "down-inactive": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"git": "p", "target": "/work", "folder": "folder-1"}])]),
        "script": folder_ls([{"id": "folder-1", "project": "p", "mount": "/m"}])},
    "down-failed": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "failed")],
            records=[("c1", None, "overlayfs-workspace-c1.service", [])]),
        "script": folder_ls([])},
    "down-notfound": {
        "setup": logs_setup(
            units=[],
            records=[("c1", None, "overlayfs-workspace-c1.service", [])]),
        "script": folder_ls([])},
    "down-error-notfound": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "error-notfound")],
            records=[("c1", None, "overlayfs-workspace-c1.service", [])]),
        "script": folder_ls([])},
    "down-sticky": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "sticky")],
        records=[("c1", None, "overlayfs-workspace-c1.service", [])])},
    "down-stop-fail": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "stop-fail")],
        records=[("c1", None, "overlayfs-workspace-c1.service", [])])},
    "down-unit-error": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "error")],
        records=[("c1", None, "overlayfs-workspace-c1.service", [])])},
    "down-unit-noactive": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "noactive")],
        records=[("c1", None, "overlayfs-workspace-c1.service", [])])},
    "down-folders-fails": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"git": "p", "target": "/work", "folder": "folder-1"}])]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"], "exit": 2, "stdout": "bad\n"}]},
    "down-folders-bad-json": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"git": "p", "target": "/work", "folder": "folder-1"}])]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"], "stdout": "{"}]},
    "down-folders-lease-string": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"git": "p", "target": "/work", "folder": "folder-1"}])]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"],
                    "stdout": "{\"folders\":[{\"id\":\"folder-1\",\"lease\":\"x\"}]}"}]},
    "down-folders-lease-pid-string": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", None, "overlayfs-workspace-c1.service",
                      [{"git": "p", "target": "/work", "folder": "folder-1"}])]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"],
                    "stdout": "{\"folders\":[{\"id\":\"folder-1\",\"lease\":{\"pid\":\"x\",\"live\":false}}]}"}]},
    "down-lock-busy": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "inactive")],
        records=[("c1", None, "overlayfs-workspace-c1.service", [])],
        extra=hold_record_lock("c1"))},
    "down-uid-other": {
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", 4242, "overlayfs-workspace-c1.service",
                      [{"git": "g", "target": "/t", "folder": "f1"}])]),
        "script": folder_ls([])},
    "down-no-systemctl": {
        "env": {"PATH": "ROOT/tmp"},
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "active")],
            records=[("c1", None, "overlayfs-workspace-c1.service", [])])},
    "ps-records": {"setup": logs_setup(
        units=[("overlayfs-workspace-alpha.service", "active"),
               ("overlayfs-workspace-beta.service", "failed"),
               ("overlayfs-workspace-gamma.service", "inactive"),
               ("overlayfs-workspace-delta.service", "partial")],
        records=[
            ("zeta", None, "overlayfs-workspace-zeta.service", [], []),
            ("alpha", None, "overlayfs-workspace-alpha.service",
             [{"kind": "git", "git": "vola", "target": "/a", "folder": "folder-1"},
              {"kind": "overlay", "git": "volb", "target": "/b/sub", "folder": "folder-2"}],
             [{"cache": "cache-a", "target": "/c", "socket": "/s/a.sock"},
              {"cache": "cache-b", "target": "/d", "socket": "/s/b.sock"}]),
            ("gamma", None, "overlayfs-workspace-gamma.service", [], None),
            ("delta", None, "overlayfs-workspace-delta.service",
             [{"git": "volc", "target": "/c", "folder": "folder-3"}], None),
            ("beta", None, "overlayfs-workspace-beta.service", [], []),
        ],
        extra=lambda case_root: open(
            os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "notes.txt"),
            "w", encoding="utf-8").write("ignored\n"))},
    "ps-name-field": {"setup": logs_setup(
        units=[("overlayfs-workspace-alpha.service", "active")],
        records=[],
        extra=setup_ps_name_field)},
    "ps-unit-error": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "error")],
        records=[("c1", None, "overlayfs-workspace-c1.service")])},
    "ps-unit-noactive": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "noactive")],
        records=[("c1", None, "overlayfs-workspace-c1.service")])},
    "ps-unit-error-notfound": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "error-notfound")],
        records=[("c1", None, "overlayfs-workspace-c1.service")])},
    "ps-record-invalid": {"setup": logs_setup(
        units=[],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        extra=lambda case_root: open(
            os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "c1.json"), "w",
            encoding="utf-8").write("{\"uid\":\"x\"}"))},
    "ps-record-dir": {"setup": logs_setup(
        units=[], records=[],
        extra=lambda case_root: make_dir(case_root, "state/overlayfs-pipeline/workspaces/c1.json"))},
    "ps-record-empty": {"setup": logs_setup(units=[], records=[], extra=raw_record(""))},
    "ps-record-truncated": {"setup": logs_setup(units=[], records=[], extra=raw_record('{"name": "c1"'))},
    "ps-record-garbage": {"setup": logs_setup(units=[], records=[], extra=raw_record("{not-json"))},
    "ps-record-wrong-type": {"setup": logs_setup(units=[], records=[],
                                                 extra=raw_record('{"attachments":[1]}'))},
    "ps-state-blocked": {"setup": lambda case_root, root, repo: make_file(case_root, "state")},
    "ps-no-systemctl": {
        "env": {"PATH": "ROOT/tmp"},
        "setup": logs_setup(
            units=[("overlayfs-workspace-c1.service", "active")],
            records=[("c1", None, "overlayfs-workspace-c1.service")])},
    "ps-home-missing": {"env": {"XDG_STATE_HOME": None, "HOME": None}},
    "logs-other-uid": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", os.getuid() + 1, "overlayfs-workspace-c1.service")],
        log=b"another-caller's-output\n")},
    "logs-output-failed": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "failed")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"container-c1-started\nline two\n")},
    "logs-output-short": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"short-output\n")},
    "logs-output-large": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"".join(("line-%03d\n" % index).encode() for index in range(400)))},
    "logs-empty-log": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "inactive")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"")},
    "logs-missing-log": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")])},
    "logs-log-unreadable": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"secret-output\n",
        extra=lambda case_root: os.chmod(
            os.path.join(case_root, "run", "overlayfs-workspace", "c1.log"), 0))},
    "logs-unit-active": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"active-log\n")},
    "logs-unit-partial": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "partial")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"partial-log\n")},
    "logs-unit-noactive": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "noactive")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"noactive-log\n")},
    "logs-unit-error": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "error")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"error-log\n")},
    "logs-unit-error-notfound": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "error-notfound")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        log=b"notfound-log\n")},
    "logs-unit-unknown": {"setup": logs_setup(
        units=[],
        records=[("k1", None, "overlayfs-workspace-k1.service")],
        log=b"output-without-a-unit\n", log_name="k1")},
    "logs-record-invalid": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        extra=lambda case_root: open(
            os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "c1.json"), "w").write(
                "{\"uid\":\"x\"}"))},
    "logs-record-empty": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")], records=[], extra=raw_record(""))},
    "logs-record-truncated": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")], records=[], extra=raw_record('{"name": "c1"'))},
    "logs-record-garbage": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")], records=[], extra=raw_record("{not-json"))},
    "logs-record-wrong-type": {"setup": logs_setup(
        units=[("overlayfs-workspace-c1.service", "active")], records=[], extra=raw_record('{"name":true}'))},
    "logs-state-blocked": {"setup": lambda case_root, root, repo: make_file(case_root, "state")},
    "logs-runtime-blocked": {"setup": logs_setup(
        records=[("c1", None, "overlayfs-workspace-c1.service")],
        extra=lambda case_root: make_file(case_root, "run"))},
    "logs-no-systemctl": {
        "env": {"PATH": "ROOT/tmp"},
        "setup": logs_setup(
            records=[("c1", None, "overlayfs-workspace-c1.service")],
            log=b"log-before-unit\n")},
    "agent-status-output": {"script": [{"argv": ["status"], "stdout": "status-line\n"}]},
    "agent-status-refused": {"script": [{"argv": ["status"], "exit": 3, "error": "refused here",
                                         "request": "abcdef012345"}]},
    "agent-status-exit": {"script": [{"argv": ["status"], "exit": 7}]},
    "agent-ls-json-output": {"script": [{"argv": ["ls", "-json"], "stdout": "{\"folders\":[]}\n"}]},
    "agent-sync-repo": {"cwd": "repo", "script": [
        {"argv": ["sync"], "exit": 0,
         "folder_head": ["1111111111111111111111111111111111111111"]}]},
    "agent-sync-tmp-missing": {"env": {"TMPDIR": "ROOT/no-tmp"}},
    "agent-explain-rev": {"cwd": "repo", "script": [
        {"prefix": ["explain"], "exit": 0,
         "folder_head": ["2222222222222222222222222222222222222222"]}]},
    "agent-explain-bad-rev": {"cwd": "repo"},
    "agent-connect-missing": {"env": {"BUILD_SNAPSHOTTER_AGENT": "ROOT/no-agent.sock"}},
    # SIGTERM during the gated reply of the agent channel requests: Go's
    # agentClient returns callRequestReply's context error and Main prints the
    # INFO `cancelled` line with op=agent, exit 1.
    "agent-cancel-status-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"argv": ["status"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    "agent-cancel-sync-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"argv": ["sync"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # `workspace rm` cases: the trimmed systemctl stand-in, a record with
    # attachments, and scripted folder ls/release replies.
    "rm-other-uid": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", [rm_attachment()], os.getuid() + 1, None)])},
    "rm-record-invalid": {"setup": rm_setup(
        records=[("c1", [], None, None)],
        extra=lambda case_root: open(
            os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "c1.json"), "w").write(
                "{\"uid\":\"x\"}"))},
    "rm-state-blocked": {"setup": lambda case_root, root, repo: make_file(case_root, "state")},
    "rm-unit-active": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "active")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-activating": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "activating")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-deactivating": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "deactivating")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-reloading": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "reloading")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-failed": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "failed")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-unit-error": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "error")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-noactive": {"setup": rm_setup(
        units=[("overlayfs-workspace-c1.service", "noactive")],
        records=[("c1", [rm_attachment()], None, None)])},
    "rm-unit-unknown": {
        "setup": rm_setup(units=[], records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-no-systemctl": {
        "env": {"PATH": "ROOT/tmp"},
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)])},
    "rm-leased": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True},
                                             lease={"pid": 4242, "live": True})))]},
    "rm-lease-dead": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True},
                                             lease={"pid": 4242, "live": False}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-dirty": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": False})))]},
    "rm-git-work": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder(
            "folder-1",
            shadow={"clean": True, "git_work": ["stash@{0}", "staged", "branch-a", "branch-b", "branch-c",
                                                "branch-d"]})))]},
    "rm-ignored-work": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder(
            "folder-1",
            shadow={"clean": True, "ignored_work": ["build/out.o", "build/a", "build/b", "build/c", "build/d",
                                                    "build/e"]})))]},
    "rm-noshadow": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1")))]},
    "rm-shadow-null": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None)))]},
    "rm-folder-absent": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls('{"folders":[]}')]},
    "rm-multi-dirty": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment("p", "folder-1"), rm_attachment("q", "folder-2")], None, None)]),
        "script": [rm_ls(rm_folders(
            rm_folder("folder-2", shadow={"clean": False}),
            rm_folder("folder-1")))]},
    "rm-folder-ls-fails": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"], "exit": 1, "stdout": "boom\n"}]},
    "rm-folder-bad-json": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [{"argv": ["folder", "-op", "ls", "-json"], "stdout": "{"}]},
    "rm-folder-shadow-bad-type": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow="bad")))]},
    "rm-folder-git-work-elem": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1",
                                            shadow={"clean": True, "git_work": [1]})))]},
    "rm-changes-clean": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"clean": True}))), rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-changes-file": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"clean": False, "paths": ["who", "d/x (deleted)", "a", "b", "c", "and more"]})))]},
    "rm-changes-unreadable": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"clean": False, "error": "the folder is lost: <why>"})))]},
    "rm-changes-null": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes=None)))]},
    "rm-changes-empty": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={})))]},
    "rm-changes-bad-type": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes="x")))]},
    "rm-changes-bad-clean": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"clean": 1})))]},
    "rm-changes-bad-paths": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"paths": "x"})))]},
    "rm-changes-bad-path-elem": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"paths": ["a", 1]})))]},
    "rm-changes-bad-error": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow=None, changes={"error": []})))]},
    "rm-discard": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": False}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-discard-after": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": False}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-discard-single-dash": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": False}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-remove": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True}))),
                   rm_release("folder-1", stdout="released folder-1\n")]},
    "rm-remove-two-folders": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment("p", "folder-1"), rm_attachment("q", "folder-2")], None, None)]),
        "script": [rm_ls(rm_folders(
            rm_folder("folder-2", project="q", shadow={"clean": True}),
            rm_folder("folder-1", shadow={"clean": True}))),
            rm_release("folder-1", stdout="released folder-1\n"),
            rm_release("folder-2", stdout="released folder-2\n")]},
    "rm-release-fails": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True}))),
                   rm_release("folder-1", exit=1, stdout="boom\n")]},
    "rm-release-refused": {
        "setup": rm_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            records=[("c1", [rm_attachment()], None, None)]),
        "script": [rm_ls(rm_folders(rm_folder("folder-1", shadow={"clean": True}))),
                   rm_release("folder-1", exit=2, error="busy", request="r2")]},
    # `workspace run-container` cases (internal/engine/workspace_bridge.go).
    "rc-empty": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-help": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-unknown-flag": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-flag-novalue": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-up-pid-zero": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-two-names": {"setup": rc_setup(has_record=False, go_marker=False)},
    "rc-no-record": {"setup": rc_setup(has_record=False)},
    "rc-other-uid": {
        "setup": rc_setup(uid=os.getuid() + 1, native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_script()},
    "rc-no-fifo": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, go_marker=False),
        "script": rc_script()},
    "rc-no-bwrap": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "env": {"PATH": "ROOT/tmp"},
        "script": rc_script()},
    "rc-simple": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_script()},
    "rc-simple-exit": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, bwrap_exit=3),
        "script": rc_script()},
    "rc-bwrap-flag": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_script()},
    "rc-bwrap-env": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "env": {"BWRAP_BIN": "ROOT/bin/bwrap"},
        "script": rc_script()},
    "rc-control-socket": {
        "setup": rc_control_setup,
        "env": {"BUILD_SNAPSHOTTER_CONTROL": "ROOT/other.sock"},
        "script": rc_script()},
    "rc-lease-renew": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, wait_marker=True),
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 3}}),
             "marker": {"at": 2, "path": "@CASE@/tmp/renewed"}},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ]},
    "rc-lease-renew-fail": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, wait_marker=True),
        "script": [
            {"prefix": ["folder", "-op", "lease"], "max_calls": 1,
             "stdout": json.dumps({"lease": {"idle_seconds": 3}})},
            {"prefix": ["folder", "-op", "lease"], "stdout": "",
             "marker": {"at": 1, "path": "@CASE@/tmp/renewed"}},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ]},
    "rc-lease-refused": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": [{"prefix": ["folder", "-op", "lease"], "exit": 2, "stdout": "denied\n"}]},
    "rc-lease-bad-json": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": [{"prefix": ["folder", "-op", "lease"],
                    "stdout": json.dumps({"lease": {"idle_seconds": "x"}})}]},
    "rc-lease-unlease-fail": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 0}})},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
            {"prefix": ["folder", "-op", "unlease"], "drop": True},
        ]},
    "rc-overlay-only": {
        "setup": rc_setup(native={"options": [{"proc": ["/proc"]}]},
                          attachments=[{"kind": "overlay", "git": "o", "target": "/o", "folder": "folder-1"}]),
        "script": rc_views_script([rc_view("folder-1", "/mnt/o")])},
    "rc-git-beside-overlay": {
        "setup": rc_setup(native={"options": [{"proc": ["/proc"]}]},
                          attachments=[{"kind": "git", "git": "g", "target": "/a", "folder": "folder-1"},
                                       {"kind": "overlay", "git": "o", "target": "/o", "folder": "folder-2"}]),
        "script": rc_views_script([
            rc_view("folder-1", "/mnt/g", repo="/srv/store/root", repo_mount="/srv/store", git_store=RC_STORE),
            rc_view("folder-2", "/mnt/o")])},
    "rc-multi-git": {
        "setup": rc_setup(native={"options": [{"chdir": ["/b"]}]},
                          attachments=[{"git": "g1", "target": "/a", "folder": "folder-1"},
                                       {"git": "g2", "target": "/b", "folder": "folder-2"}]),
        "script": rc_views_script([
            rc_view("folder-1", "/mnt/g1", repo="/srv/canon/r1.git", repo_mount="/mnt/r1", git_store=RC_STORE),
            rc_view("folder-2", "/mnt/g2", repo="/srv/canon/r2.git", repo_mount="/mnt/r2", git_store=RC_STORE)])},
    "rc-worktree-none": {
        "setup": rc_setup(native={"options": [{"chdir": ["/elsewhere"]}]},
                          attachments=[{"git": "g1", "target": "/a", "folder": "folder-1"},
                                       {"git": "g2", "target": "/b", "folder": "folder-2"}]),
        "script": rc_views_script([
            rc_view("folder-1", "/mnt/g1", repo="/srv/canon/r1.git", repo_mount="/mnt/r1", git_store=RC_STORE),
            rc_view("folder-2", "/mnt/g2", repo="/srv/canon/r2.git", repo_mount="/mnt/r2", git_store=RC_STORE)])},
    "rc-no-mount": {
        "setup": rc_setup(native={"options": [{"chdir": ["/work"]}]}, attachments=RC_ATTACHMENT),
        "script": rc_views_script([rc_view("folder-1", "")])},
    "rc-unleased": {
        "setup": rc_setup(native={"options": [{"chdir": ["/work"]}]}, attachments=RC_ATTACHMENT),
        "script": rc_views_script([rc_view("folder-1", "/mnt/upper", lease={"pid": 1, "live": False})])},
    "rc-no-repo-mount": {
        "setup": rc_setup(native={"options": [{"chdir": ["/work"]}]}, attachments=RC_ATTACHMENT),
        "script": rc_views_script([rc_view("folder-1", "/mnt/upper", repo="/srv/canon/repo.git",
                                           repo_mount="", git_store=RC_STORE)])},
    "rc-overlap": {
        "setup": rc_setup(native={"options": [{"chdir": ["/work"]}]}, attachments=RC_ATTACHMENT),
        "script": rc_views_script([rc_view("folder-1", "/mnt/upper", repo="/work/sub",
                                           repo_mount="/mnt/repo", git_store=RC_STORE)])},
    "rc-cache-bind": {
        "setup": rc_cache_setup(),
        "script": rc_views_script([])},
    "rc-cache-missing": {
        "setup": rc_setup(native={"options": [{"proc": ["/proc"]}]}, attachments=[], caches=RC_CACHE),
        "script": rc_views_script([])},
    "rc-cache-changed": {
        "setup": rc_cache_setup(inode_delta=1),
        "script": rc_views_script([])},
    "rc-ls-bad-json": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout="{")},
    "rc-ls-non-json": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout="[]")},
    "rc-native-number": {
        "setup": rc_setup(native={
            "options": [{"chdir": ["/work"]}],
            "numbers": [1, 2.5, 0.1, -0.0, 9007199254740993, 1e21, 1e-7, 1e-6, 1.5e-7, 1e-9, 1e-10,
                        1e20, 123456789012345678901234567890]}),
        "script": rc_script()},
    "rc-native-not-object": {
        "setup": rc_setup(native=[1, 2], attachments=[]),
        "script": rc_views_script([])},
    "rc-options-not-array": {
        "setup": rc_setup(native={"options": {"bind": ["/bad", "/bad"]}, "command": ["/bin/true"]},
                          attachments=RC_ATTACHMENT),
        "script": rc_script()},
    "rc-no-native": {
        "setup": rc_setup(attachments=[], caches=None),
        "script": rc_views_script([])},
    "rc-view-folders-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": "x"}))},
    "rc-view-item-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": [1]}))},
    "rc-view-mount-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": [
            {"id": "folder-1", "mount": 1, "lease": {"pid": 1, "live": True}}]}))},
    "rc-view-lease-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": [
            {"id": "folder-1", "mount": "/m", "lease": "x"}]}))},
    "rc-view-pid-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": [
            {"id": "folder-1", "mount": "/m", "lease": {"pid": "x", "live": True}}]}))},
    "rc-view-store-type": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script([], ls_stdout=json.dumps({"folders": [
            {"id": "folder-1", "mount": "/m", "lease": {"pid": 1, "live": True}, "git_store": "x"}]}))},
    "rc-sigterm": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT,
                          sleep_seconds="2", start_marker=True),
        "script": rc_script(),
        "signal": {"sig": signal.SIGTERM, "after": "@CASE@/tmp/started"}},
    "rc-sighup": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT,
                          sleep_seconds="2", start_marker=True),
        "script": rc_script(),
        "signal": {"sig": signal.SIGHUP, "after": "@CASE@/tmp/started"}},
    "rc-sigint": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT,
                          sleep_seconds="0.5", start_marker=True),
        "script": rc_script(),
        "signal": {"sig": signal.SIGINT, "after": "@CASE@/tmp/started"}},
    "rc-child-signaled": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, signal_self=True),
        "script": rc_script()},
    "rc-ready-fail": {
        "setup": rc_ready_fail_setup,
        "script": rc_script()},
    "rc-yml-write-fail": {
        "setup": rc_yml_fail_setup,
        "script": rc_script()},
    "rc-cancel-handshake": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, go_fifo=True),
        "script": [],
        "signal": {"sig": signal.SIGINT,
                   "after_fifo": "@CASE@/run/overlayfs-workspace/c1.go"}},
    "rc-cancel-sigterm": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT, go_fifo=True),
        "script": [],
        "signal": {"sig": signal.SIGTERM,
                   "after_fifo": "@CASE@/run/overlayfs-workspace/c1.go"}},
    "rc-cancel-lease": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 0}}),
             "gate": {"marker": "@CASE@/tmp/lease-seen", "wait_for": "@CASE@/tmp/lease-go"}},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ],
        "signal": {"sig": signal.SIGTERM, "after": "@CASE@/tmp/lease-seen",
                   "then_touch": "@CASE@/tmp/lease-go"}},
    "rc-cancel-ls": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 0}})},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS,
             "gate": {"marker": "@CASE@/tmp/ls-seen", "wait_for": "@CASE@/tmp/ls-go"}},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ],
        "signal": {"sig": signal.SIGINT, "after": "@CASE@/tmp/ls-seen",
                   "then_touch": "@CASE@/tmp/ls-go"}},
    "rc-record-invalid": {
        "setup": rc_record_invalid_setup,
        "script": []},
    "rc-up-gone": {
        "setup": rc_setup(attachments=[], go_marker=True),
        "script": []},
    "rc-handshake-blocked": {
        "setup": rc_runtime_blocked_setup,
        "script": []},
    "rc-state-blocked": {
        "setup": rc_state_blocked_setup,
        "script": []},
    "rc-home-missing": {
        "setup": rc_setup(has_record=False, go_marker=False),
        "env": {"XDG_STATE_HOME": None, "HOME": None},
        "script": []},
    "rc-renew-after-sigterm": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT,
                          trap_sleep_seconds="1.3", start_marker=True),
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 1.5}})},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ],
        "signal": {"sig": signal.SIGTERM, "after": "@CASE@/tmp/started"}},
    "rc-sigterm-before-spawn": {
        "setup": rc_yml_fifo_setup,
        "script": [
            {"prefix": ["folder", "-op", "lease"],
             "stdout": json.dumps({"lease": {"idle_seconds": 0}})},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": RC_FOLDER_LS,
             "marker": {"at": 1, "path": "@CASE@/tmp/ls-replied"}},
            {"prefix": ["folder", "-op", "unlease"], "stdout": ""},
        ],
        "signal": {"sig": signal.SIGTERM, "after": "@CASE@/tmp/ls-replied",
                   "delay": 0.4,
                   "then_read_fifo": "@CASE@/run/overlayfs-workspace/c1.yml"}},
    "rc-dup-chdir-keys": {
        "setup": rc_dup_chdir_setup,
        "script": rc_views_script([
            rc_view("fa", "/mnt/ua", repo="/repo/a.git", repo_mount="/mnt/fa", git_store=RC_STORE),
            rc_view("fb", "/mnt/ub", repo="/repo/b.git", repo_mount="/mnt/fb", git_store=RC_STORE)])},
    "rc-ls-case-insensitive": {
        "setup": rc_setup(native=RC_NATIVE, attachments=RC_ATTACHMENT),
        "script": rc_views_script(
            None, ls_stdout=RC_FOLDER_LS.replace('"id"', '"ID"').replace('"mount"', '"Mount"'))},
    # `workspace up -name/--name` cases (internal/engine/workspace_up.go,
    # Part 1 of tests/WSCLIUP-PLAN.md). Every setup installs the scripted
    # systemctl, the fake bwrap and a systemd-run stand-in that fails loudly.
    "up-name-no-file": {"setup": up_setup(container=None)},
    "up-name-empty-name": {"setup": up_setup(container=None)},
    "up-name-f-missing-value": {"setup": up_setup(container=None)},
    "up-name-unknown-flag": {"setup": up_setup(container=None)},
    "up-name-extra-arg": {"setup": up_setup()},
    "up-name-positional-first": {"setup": up_setup()},
    "up-name-equals": {"setup": up_setup(
        container="volumes: [{name: p, target: /a}]\ncommand: [/bin/true]\n")},
    "up-name-bad-name-upper": {"setup": up_setup(container=None)},
    "up-name-bad-name-49": {"setup": up_setup(container=None)},
    "up-name-bad-name-leading-dash": {"setup": up_setup(container=None)},
    "up-name-bad-name-slash": {"setup": up_setup(container=None)},
    "up-name-file-missing": {"setup": up_setup(container=None)},
    "up-name-file-dir": {"setup": up_setup(container=None, extra=lambda c: make_dir(c, "c1.yml"))},
    "up-name-yaml-empty": {"setup": up_setup(container="")},
    "up-name-yaml-null": {"setup": up_setup(container="null\n")},
    "up-name-yaml-list": {"setup": up_setup(container="- a\n- b\n")},
    "up-name-yaml-syntax-flow": {"setup": up_setup(container="command: [unclosed\n")},
    "up-name-yaml-syntax-tab": {"setup": up_setup(container="command:\n\t- /bin/true\n")},
    "up-name-yaml-anchor": {"setup": up_setup(
        container="options: &a [proc: [/proc]]\ncommand: [/bin/true]\n")},
    "up-name-yaml-tag": {"setup": up_setup(container="command: [!!str /bin/true]\n")},
    "up-name-yaml-merge": {"setup": up_setup(
        container="base: &b {a: 1}\n<<: *b\ncommand: [/bin/true]\n")},
    "up-name-yaml-dup-key": {"setup": up_setup(
        container="command: [/bin/true]\ncommand: [/bin/false]\n")},
    "up-name-yaml-volumes": {"setup": up_setup(
        container="volumes: [{name: p, target: /a}]\ncommand: [/bin/true]\n")},
    "up-name-yaml-multidoc": {
        "setup": up_setup(container=UP_CONTAINER + "---\nother: [bad\n"),
        "script": up_create_refused_script()},
    "up-name-mount-not-list": {"setup": up_setup(container="gits: x\ncommand: [/bin/true]\n")},
    "up-name-mount-not-map": {"setup": up_setup(container="gits: [x]\ncommand: [/bin/true]\n")},
    "up-name-mount-bad-name": {"setup": up_setup(container="gits: [{name: P, target: /a}]\ncommand: [/bin/true]\n")},
    "up-name-mount-repeat-name": {"setup": up_setup(
        container="gits: [{name: p, target: /a}, {name: p, target: /b}]\ncommand: [/bin/true]\n")},
    "up-name-mount-target-rel": {"setup": up_setup(container="gits: [{name: p, target: a}]\ncommand: [/bin/true]\n")},
    "up-name-mount-target-root": {"setup": up_setup(container="gits: [{name: p, target: /}]\ncommand: [/bin/true]\n")},
    "up-name-mount-target-dot": {"setup": up_setup(
        container="gits: [{name: p, target: /a/./b}]\ncommand: [/bin/true]\n")},
    "up-name-mount-overlap": {"setup": up_setup(
        container="gits: [{name: p, target: /a}]\ncaches: [{name: redis, target: /a/b}]\ncommand: [/bin/true]\n")},
    "up-name-mount-overlay-rules": {"setup": up_setup(
        container="overlays: [{name: O, target: /a}]\ncommand: [/bin/true]\n")},
    "up-name-native-doc": {
        "setup": up_setup(
            container=(
                "zebra: last\n"
                "options:\n"
                "  - ro-bind: [/usr, /usr]\n"
                "  - chdir: [/work]\n"
                "  - setenv: [NAME, 'a <b> & \"c\"']\n"
                "command: [/bin/true, /etc/passwd]\n"
                "overlays:\n"
                "  - name: o\n"
                "    target: /o\n"
                "gits:\n"
                "  - name: p\n"
                "    target: /work\n"
                "numbers: [1, -2, 1.5, 1e3]\n"
                "unicode: 'naïve ✓'\n"
                "block: |\n"
                "  line1\n"
                "  line2\n"
                "empty_scalar:\n"
                "tilde: ~\n"
                "a: {z: 1, a: 2}\n"),
            check_exit=1, message="native refused\n")},
    "up-name-check-refused": {
        "setup": up_setup(check_exit=1, message="unknown key thing\nsecond line   \n\n")},
    "up-name-check-missing": {"setup": up_setup()},
    "up-name-check-bare-missing": {"setup": up_setup(), "env": {"BWRAP_BIN": "nosuchbwrap"}},
    "up-name-check-env-bwrap": {
        "setup": up_setup(check_exit=1, message="refused env\n"),
        "env": {"BWRAP_BIN": "ROOT/bin/bwrap"}},
    "up-name-check-path-bwrap": {"setup": up_setup(check_exit=1, message="refused path\n")},
    "up-name-check-ok-then-ls-fails": {
        "setup": up_setup(),
        "script": up_ls_fails_script()},
    "up-name-runtime-blocked": {"setup": up_setup(extra=lambda c: make_file(c, "run"))},
    "up-name-state-blocked": {"setup": up_setup(extra=lambda c: make_file(c, "state"))},
    "up-name-home-missing": {
        "setup": up_setup(),
        "env": {"XDG_STATE_HOME": None, "HOME": None}},
    "up-name-lock-busy": {"setup": up_setup(extra=up_lock_busy)},
    "up-name-record-invalid": {"setup": up_setup(extra=raw_record("{bad\n"))},
    "up-name-unit-active": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "active")])},
    "up-name-unit-activating": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "activating")])},
    "up-name-unit-deactivating": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "deactivating")])},
    "up-name-unit-reloading": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "reloading")])},
    "up-name-unit-inactive": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": up_ls_fails_script()},
    "up-name-unit-failed": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "failed")]),
        "script": up_ls_fails_script()},
    "up-name-unit-error": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "error")])},
    "up-name-unit-noactive": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "noactive")])},
    "up-name-unit-error-notfound": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "error-notfound")]),
        "script": up_ls_fails_script()},
    "up-name-systemctl-missing": {
        "setup": up_setup(),
        "env": {"PATH": "ROOT/tmp"}},
    "up-name-ls-fails": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": up_ls_fails_script()},
    "up-name-ls-non-json": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [{"prefix": ["folder", "-op", "ls"], "stdout": "plain\n"}]},
    "up-name-ls-bad-type": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [{"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":"x"}'}]},
    "up-name-folder-other-project": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [{"prefix": ["folder", "-op", "ls"],
                    "stdout": json.dumps({"folders": [{"id": up_folder_id("c1", "p"), "project": "other"}]})}]},
    "up-name-folder-overlay-other-project": {
        "setup": up_setup(container=UP_OVERLAY_CONTAINER,
                          units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [{"prefix": ["folder", "-op", "ls"],
                    "stdout": json.dumps({"folders": [{"id": up_folder_id("c1", "o"), "project": "other"}]})}]},
    "up-name-create-refused": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": up_create_refused_script()},
    "up-name-create-partial": {
        "setup": up_setup(container=UP_TWO_GITS, units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create", "-project", "p"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "create", "-project", "q"], "exit": 3, "error": "no such project",
             "request": "r2"},
        ]},
    "up-name-existing-then-refused": {
        "setup": up_setup(container=UP_TWO_GITS, units=[("overlayfs-workspace-c1.service", "inactive")]),
        "script": [
            {"prefix": ["folder", "-op", "ls"],
             "stdout": json.dumps({"folders": [{"id": up_folder_id("c1", "p"), "project": "p"}]})},
            {"prefix": ["folder", "-op", "create"], "exit": 3, "error": "no such project", "request": "r1"},
        ]},
    "up-name-record-restored-other-uid": {
        "setup": up_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            old_record={"uid": os.getuid() + 1, "native": {"command": ["/bin/false"]}}),
        "script": up_create_refused_script()},
    "up-name-cache-missing": {
        "setup": up_setup(container=UP_CACHE_CONTAINER)},
    "up-name-cache-record-bad": {
        "setup": up_cache_record_setup("{bad")},
    "up-name-cache-record-type": {
        "setup": up_cache_record_setup('{"name": 1}')},
    "up-name-cache-inode-type": {
        "setup": up_cache_record_setup('{"name": "redis", "socket": "/x", "inode": ["a", 2]}')},
    "up-name-cache-top-list": {
        "setup": up_cache_record_setup("[]")},
    "up-name-cache-socket-absent": {
        "setup": up_setup(container=UP_CACHE_CONTAINER, extra=lambda c: write_cache_record(
            c, "redis", os.path.join(c, "absent.sock"), inode=[1, 2]))},
    "up-name-cache-not-socket": {
        "setup": up_setup(container=UP_CACHE_CONTAINER, extra=lambda c: write_cache_record(
            c, "redis", os.path.join(c, "c1.yml"), inode=[1, 2]))},
    "up-name-cache-control-socket": {
        "setup": up_cache_control_setup("up-name-cache-control-socket")},
    "up-name-cache-replaced": {
        "setup": up_setup(container=UP_CACHE_CONTAINER, extra=lambda c: (
            make_unix_socket(os.path.join(c, "cache.sock")),
            write_cache_record(c, "redis", os.path.join(c, "cache.sock"),
                               inode=[os.stat(os.path.join(c, "cache.sock")).st_dev,
                                      os.stat(os.path.join(c, "cache.sock")).st_ino + 1])))},
    "up-name-cache-ok": {
        "setup": up_cache_socket_setup(check_exit=1, message="after cache\n")},
    # Part 2 step 10 cases: the unit start through the fake systemd-run and the
    # bridge stand-in. UNIT is the container's unit name.
    "up-name-fifo-exists": {
        "setup": up_setup(
            units=[("overlayfs-workspace-c1.service", "inactive")],
            extra=lambda c: (
                os.makedirs(os.path.join(c, "run", "overlayfs-workspace", "c1.go"), exist_ok=True),
                write_fixture_file(os.path.join(c, "run", "overlayfs-workspace", "c1.go", "child"), b"x", 0o600, 1))),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
        ]},
    "up-name-simple": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0, "bridge": True}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    "up-name-record-mixed": {
        "setup": up_setup(
            container=(
                "options:\n"
                "  - chdir: [/work]\n"
                "gits:\n"
                "  - name: p\n"
                "    target: /work\n"
                "overlays:\n"
                "  - name: o\n"
                "    target: /over\n"
                "caches:\n"
                "  - name: redis\n"
                "    target: /run/redis.sock\n"
                "command: [/bin/true]\n"),
            units=[("overlayfs-workspace-c1.service", "inactive")],
            systemd_run={"state": "active", "exit": 0, "bridge": True},
            extra=lambda c: (
                make_unix_socket(os.path.join(c, "cache.sock")),
                write_cache_record(c, "redis", os.path.join(c, "cache.sock")))),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    "up-name-lease-refused": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "exit": 3, "error": "already leased", "request": "r2",
             "stdout": "busy\n"},
        ]},
    "up-name-lease-partial": {
        "setup": up_setup(container=UP_TWO_GITS, units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease", "-id", up_folder_id("c1", "p")],
             "stdout": '{"lease":{"idle_seconds":0}}'},
            {"prefix": ["folder", "-op", "lease", "-id", up_folder_id("c1", "q")],
             "exit": 3, "error": "already leased", "request": "r2", "stdout": "busy\n"},
        ]},
    "up-name-no-mainpid": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "failed", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
        ]},
    "up-name-systemd-run-failed": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"exit": 5, "message": "unit boot refused\n"}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
        ]},
    "up-name-systemd-run-missing": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          install_systemd_run=False),
        "env": {"PATH": "ROOT/bin"},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
        ]},
    "up-name-start-failed-log": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}',
             "write": [
                 {"path": "@CASE@/bin/systemctl.units",
                  "text": "overlayfs-workspace-c1.service failed\n"},
                 {"path": "@CASE@/run/overlayfs-workspace/c1.log",
                  "text": "sandbox says boom\n\n"},
             ]},
        ]},
    "up-name-unwind-stop-unconfirmed": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "sticky", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "exit": 3, "error": "already leased", "request": "r2",
             "stdout": "busy\n"},
        ]},
    "up-name-root-userns": {
        "wrap": ["unshare", "-r"],
        "setup": up_setup()},
    "up-name-release-bwrap": {
        "self_copy": {"bwrap_exit": 1, "bwrap_message": "release bwrap refused\n"},
        "setup": up_setup(check_exit=0),
        "script": []},
    "up-name-cancel-release-go": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0},
                          extra=install_cancel_systemctl),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    "up-name-cancel-wait-ready": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0, "bridge": "reader"},
                          extra=install_cancel_systemctl),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    # SIGTERM while `folder -op create` waits for its reply (the reviewer's
    # probe_cancel_call.py): the reply is held until the signal has landed, so
    # the up is cancelled mid-call and must not run systemd-run or release.
    "up-name-cancel-create": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}',
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM while `folder -op ls` waits for its reply: the cancelled up must
    # not go on to create the folder.
    "up-name-cancel-ls": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")]),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}',
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
            {"prefix": ["folder", "-op", "create"], "exit": 3, "error": "no", "request": "r1"},
        ]},
    "up-name-start-failed-log-long": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          systemd_run={"state": "active", "exit": 0}),
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}',
             "write": [
                 {"path": "@CASE@/bin/systemctl.units",
                  "text": "overlayfs-workspace-c1.service failed\n"},
                 {"path": "@CASE@/run/overlayfs-workspace/c1.log",
                  "text": "A" * 1500 + "\n" + "B" * 1500 + "\n"},
             ]},
        ]},
    # SIGTERM during the stand-in systemd-run (review r2 probe_midrun.py): Go
    # reports "failed (exit -1): partial-output", not "context canceled".
    "up-name-sigterm-midrun-exec": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          extra=lambda case_root: install_midrun_systemd_run(case_root, True)),
        "signal": {"after": "@CASE@/run-started", "sig": signal.SIGTERM, "delay": 0.2},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    "up-name-sigterm-midrun-fork": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          extra=lambda case_root: install_midrun_systemd_run(case_root, False)),
        "signal": {"after": "@CASE@/run-started", "sig": signal.SIGTERM, "delay": 0.2},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    # SIGTERM during the stand-in `bwrap --check` (probe_midrun_check.py): Go
    # reports "the native configuration is refused: check-partial".
    "up-name-sigterm-mid-check": {
        "setup": up_setup(units=[("overlayfs-workspace-c1.service", "inactive")],
                          extra=install_midrun_bwrap_check),
        "signal": {"after": "@CASE@/check-started", "sig": signal.SIGTERM, "delay": 0.2},
        "script": [
            {"prefix": ["folder", "-op", "ls"], "stdout": '{"folders":[]}'},
            {"prefix": ["folder", "-op", "create"], "stdout": '{"id":"x"}'},
            {"prefix": ["folder", "-op", "lease"], "stdout": '{"lease":{"idle_seconds":0}}'},
        ]},
    # SIGTERM during the gated reply to `workspace folder lease` (the generic
    # client relay): Go's callRequestReply closes the connection on ctx.Done
    # and Main prints the INFO `cancelled` line with op=folder, exit 1.
    "cancel-folder-lease-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["folder", "-op", "lease"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated reply to the project form of `workspace up`:
    # Go's clientUp relays the request under ctx and reports the `cancelled`
    # line with op=up, exit 1.
    "cancel-up-control-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["up"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated `project` reply of `workspace git ls`: Go's
    # workspaceGitNames wraps the context error as "listing the gits" and Main
    # reports the INFO `cancelled` line with op=workspace, exit 1.
    "cancel-git-ls-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"argv": ["project"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated `up --source` reply of `workspace git create`:
    # Go's workspaceGitCreate returns clientUp's context error unwrapped.
    "cancel-git-create-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["up"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated `project` reply of `workspace overlay ls`: Go's
    # workspaceOverlayNames wraps the context error as "listing the overlays"
    # and Main reports the INFO `cancelled` line with op=workspace, exit 1.
    "cancel-overlay-ls-sigterm": {
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"argv": ["project"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated `up -kind overlay` reply of `workspace overlay
    # create`: Go's clientOverlayUp wraps the context error as "overlay create".
    "cancel-overlay-create-sigterm": {
        "setup": setup_overlay_mini,
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
        "script": [
            {"prefix": ["up"], "stdout": "",
             "gate": {"marker": "@CASE@/gate.seen", "wait_for": "@CASE@/gate.go"}},
        ]},
    # SIGTERM during the gated `systemctl --user show` of `workspace ps`: Go's
    # workspaceUserTool waits for the child and returns ctx.Err(); Main prints
    # the INFO `cancelled` line with op=workspace, exit 1.
    "ps-cancel-sigterm": {
        "setup": gated_local_setup("show", records=[("c1", None, "overlayfs-workspace-c1.service", [])]),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
    },
    # SIGTERM during the gated `systemctl --user stop` of `workspace down`:
    # Go finishes the stop, then workspaceUnitShow's own systemctl call also
    # returns ctx.Err(); Main prints the `cancelled` line, exit 1.
    "down-cancel-sigterm": {
        "setup": gated_local_setup(
            "stop", records=[("c1", None, "overlayfs-workspace-c1.service",
                              [{"kind": "git", "git": "p", "target": "/work", "folder": "folder-1"}])]),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
    },
    # SIGTERM during the gated `systemctl --user show` of `workspace rm`: Go's
    # workspaceRm returns workspaceUnitShow's ctx.Err(); cancelled line, exit 1.
    "rm-cancel-sigterm": {
        "setup": gated_local_setup("show",
                                   records=[("c1", None, "overlayfs-workspace-c1.service", [rm_attachment()])]),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
    },
    # SIGTERM during the gated `systemctl --user show` after `workspace logs`
    # printed its file: the log stays on stdout, Main prints the cancelled
    # line, exit 1.
    "logs-cancel-sigterm": {
        "setup": gated_local_setup("show",
                                   records=[("c1", None, "overlayfs-workspace-c1.service", [])],
                                   log=b"log-before-unit\n"),
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
    },
    # SIGTERM while the local `git rev-parse` of `up -source` blocks, then git
    # exits 128: Go's Main still reports the client-side refusal as the INFO
    # `cancelled` line with after=<the git failure> and the same exit 128.
    "cancel-probe-signal-then-refusal": {
        "setup": setup_blocking_failing_git,
        "env": {"PATH": "ROOT/bin" + os.pathsep + os.environ["PATH"]},
        "signal": {"after": "@CASE@/gate.seen", "sig": signal.SIGTERM, "delay": 0.2,
                   "then_touch": "@CASE@/gate.go"},
    },
}
for _name in ("overlay-create-ok-equals", "overlay-create-root-first", "overlay-create-relative",
              "overlay-create-name-48"):
    CASE_CONFIG.setdefault(_name, {}).setdefault("script", [{"prefix": ["up"], "exit": 0}])
for _name in ("git-create-ok", "git-create-ok-equals", "git-create-ok-flag-last", "git-create-trailing-slash",
              "git-create-ok-env", "git-create-dot-dir", "git-create-up-fails", "git-create-up-refused",
              "git-create-runtime-blocked"):
    CASE_CONFIG.setdefault(_name, {}).setdefault("script", [{"prefix": ["up"], "exit": 0}])


# Raw record files handed to `workspace logs NAME` and `workspace ps`: Go's
# decoding of invalid UTF-8 and lone surrogates (U+FFFD replacement), of
# duplicate and case-folded keys (every occurrence decodes, the last wins, any
# wrong-typed one is an error), and the review's probe.py/probe2.py documents.
# Every expected value is recorded from the Go binary.
_RV_U = "overlayfs-workspace-c1.service"
_RV_UID = str(os.getuid()).encode()
_RV_REST = b'"unit":"overlayfs-workspace-c1.service","attachments":[],"caches":[]'


def _rv(body):
    return b"{" + body + b"}"


_RV_DOCS = {
    # probe.py documents
    "esc": _rv(b'"name":"c\\u0031","uid":' + _RV_UID + b',' + _RV_REST),
    "esc-unit": _rv(b'"name":"c1","uid":' + _RV_UID + b','
                    b'"unit":"overlayfs-workspace-c\\u0031.service","attachments":[],"caches":[]'),
    "badesc": _rv(b'"name":"c\\x1","uid":' + _RV_UID + b',' + _RV_REST),
    "ctrl": _rv(b'"name":"c\x011","uid":' + _RV_UID + b',' + _RV_REST),
    "badutf8-unit": _rv(b'"name":"c1","uid":' + _RV_UID + b','
                        b'"unit":"overlayfs-workspace-c1\xff.service","attachments":[],"caches":[]'),
    "badutf8-name": _rv(b'"name":"c\xff1","uid":' + _RV_UID + b',' + _RV_REST),
    "lone-surrogate-unit": _rv(b'"name":"c1","uid":' + _RV_UID + b','
                               b'"unit":"overlayfs-workspace-c1\\ud800.service","attachments":[],"caches":[]'),
    "nested-git-array": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                            b'","attachments":[{"kind":"git","git":["x"]}],"caches":[]'),
    "nested-target-obj": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                             b'","attachments":[{"kind":"git","target":{"a":1}}],"caches":[]'),
    "caches-object": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                         b'","attachments":[],"caches":{"cache":"k"}'),
    "attach-array-of-array": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                                 b'","attachments":[[1]],"caches":[]'),
    "toplevel-array": b'[{"name":"c1"}]',
    "toplevel-null": b'null',
    "toplevel-string": b'"c1"',
    "uid-1e400": _rv(b'"name":"c1","uid":1e400,' + _RV_REST),
    "name-1e400": _rv(b'"name":1e400,"uid":' + _RV_UID + b',' + _RV_REST),
    "uid-minus0": _rv(b'"name":"c1","uid":-0,' + _RV_REST),
    "uid-1.0": _rv(b'"name":"c1","uid":1.0,' + _RV_REST),
    "uid-hugeexp": _rv(b'"name":"c1","uid":1e99999999999999999999,' + _RV_REST),
    "uid-int64max1": _rv(b'"name":"c1","uid":9223372036854775808,' + _RV_REST),
    "uid-int64min": _rv(b'"name":"c1","uid":-9223372036854775808,' + _RV_REST),
    "dup-unit-str-then-num": _rv(b'"name":"c1","uid":' + _RV_UID + b','
                                 b'"unit":"overlayfs-workspace-zz.service","unit":7,"attachments":[],"caches":[]'),
    "dup-unit-num-then-str": _rv(b'"name":"c1","uid":' + _RV_UID + b','
                                 b'"unit":7,"unit":"' + _RV_U.encode() + b'","attachments":[],"caches":[]'),
    "dup-unit-two-str": _rv(b'"name":"c1","uid":' + _RV_UID + b',' + b'"unit":"overlayfs-workspace-zz.service",'
                            b'"unit":"' + _RV_U.encode() + b'","attachments":[],"caches":[]'),
    "dup-uid": _rv(b'"name":"c1","uid":4242,"uid":' + _RV_UID + b',' + _RV_REST),
    "case-insensitive": _rv(b'"NAME":"c1","UID":' + _RV_UID + b',"Unit":"' + _RV_U.encode() +
                            b'","attachments":[],"caches":[]'),
    "trailing-garbage": _rv(b'"name":"c1","uid":' + _RV_UID + b',' + _RV_REST) + b' x',
    "unknown-field": _rv(b'"name":"c1","uid":' + _RV_UID + b',"zzz":[1,{"a":null}],' + _RV_REST),
    # probe2.py documents
    "t-1e2": b'{"uid":1e2}',
    "t-neg": b'{"uid":-99999999999999999999}',
    "t-caches1": b'{"caches":[1]}',
    "t-git7": b'{"attachments":[{"git":7}]}',
    "t-attstr": b'{"attachments":"x"}',
    "t-name-true": b'{"name":true}',
    # duplicate keys, case-folded names and surrogates beyond the probes
    "x-dup-unit-num-mid": _rv(b'"name":"c1","uid":' + _RV_UID +
                              b',"unit":"a","unit":7,"unit":"b","attachments":[],"caches":[]'),
    "x-dup-unit-err-case": _rv(b'"name":"c1","uid":' + _RV_UID +
                               b',"unit":"a","UNIT":7,"attachments":[],"caches":[]'),
    "x-dup-uid-string": _rv(b'"name":"c1","uid":4242,"uid":"7",' + _RV_REST),
    "x-dup-name": _rv(b'"name":"c1","name":"c2","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                      b'","attachments":[],"caches":[]'),
    "x-dup-attachments": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                             b'","attachments":[{"git":"a","target":"/a","folder":"fa"}],'
                             b'"attachments":[{"git":"b","target":"/b","folder":"fb"}],"caches":[]'),
    "x-dup-attachments-wrong": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                                   b'","attachments":[{"git":"a","target":"/a","folder":"fa"}],'
                                   b'"attachments":7,"caches":[]'),
    "x-case-nested": _rv(b'"NAME":"c1","UID":' + _RV_UID + b',"Unit":"' + _RV_U.encode() +
                         b'","ATTACHMENTS":[{"KIND":"git","Git":"g","TARGET":"/t","FOLDER":"f"}],'
                         b'"CACHES":[{"Cache":"k","TARGET":"/d","SOCKET":"/s/k.sock"}],'
                         b'"Control_Socket":"/cs"'),
    "x-case-nested-err": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                              b'","attachments":[{"GIT":7}],"caches":[]'),
    "x-nested-dup-case": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                             b'","attachments":[{"git":"a","GIT":"b","target":"/t","folder":"f"}],"caches":[]'),
    "x-kelvin-kind": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                         b'","attachments":[{"\\u212Aind":"git","git":"g","target":"/t","folder":"f"}],"caches":[]'),
    "x-longs-socket": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                          b'","attachments":[],"caches":[{"cache":"k","target":"/d","\\u017Focket":"/s/k.sock"}]'),
    "x-surrogate-pair-name": _rv(b'"name":"c1\\ud83d\\ude00","uid":' + _RV_UID + b',' + _RV_REST),
    "x-lone-surrogate-name": _rv(b'"name":"c1\\udc00","uid":' + _RV_UID + b',' + _RV_REST),
    "x-native-invalid": _rv(b'"name":"c1","uid":' + _RV_UID + b',"unit":"' + _RV_U.encode() +
                            b'","native":{"a":"x\xffy"},"attachments":[],"caches":[]'),
    "x-invalid-utf8-key": _rv(b'"name":"c1","uid":' + _RV_UID + b',"nam\xffe":"z",' + _RV_REST),
    "x-control-camel-ignored": _rv(b'"name":"c1","uid":' + _RV_UID + b',"ControlSocket":"/cs",' + _RV_REST),
}


def _rv_record_setup(doc):
    def setup(case_root):
        directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
        os.makedirs(directory, exist_ok=True)
        with open(os.path.join(directory, "c1.json"), "wb") as stream:
            stream.write(doc)
    return setup


for _key, _doc in _RV_DOCS.items():
    for _cmd in ("logs", "ps"):
        _name = _cmd + "-rv-" + _key
        CASES.append((_name, ["logs", "c1"] if _cmd == "logs" else ["ps"]))
        CASE_CONFIG[_name] = {"setup": logs_setup(
            units=[(_RV_U, "active"), ("overlayfs-workspace-zz.service", "failed")],
            records=[], log=b"line\n", extra=_rv_record_setup(_doc))}


def normalize(text, root=None, case_root=None):
    if case_root:
        text = text.replace(case_root, "CASE")
    if root:
        text = text.replace(root, "ROOT")
    # The caller's shell environment leaks into the recorded child env (the
    # fake bwrap logs `env`): PATH order and `_` depend on the shell that ran
    # the recorder, not on Go or C++.
    text = re.sub(r"(PATH=CASE/bin:)[^\n>]*", r"\1<HOSTPATH>", text)
    text = re.sub(r"(env: PATH=)(?!CASE/bin:)[^\n]*", r"\1<PATH>", text)
    text = re.sub(r"(\b_=)[^\n>]*", r"\1<UNDERSCORE>", text)
    text = re.sub(r"(/(?:git|overlay)-[^/\s]+-)[0-9]+(\.yml)", r"\1PID\2", text)
    text = re.sub(r"(check-[a-z0-9-]+-)[^/\s<>]+(\.yml)", r"\1PID\2", text)
    text = re.sub(r"time=[^ ]+", "time=TIME", text)
    text = re.sub(r"(?:request|invocation)=[0-9a-f]+", lambda m: m.group(0).split("=")[0] + "=ID", text)
    text = re.sub(r"pid=[0-9]+", "pid=PID", text)
    text = re.sub(r"-pid [0-9]+", "-pid PID", text)
    return re.sub(r"\(default [0-9]+\)", "(default PID)", text)


def normalize_request(text, extra_pids=()):
    request = json.loads(text)
    argv = request.get("argv", [])
    pids = {str(os.getpid()), *(str(pid) for pid in extra_pids if pid is not None)}
    for index, word in enumerate(argv):
        if word == "-pid" and index + 1 < len(argv) and argv[index + 1] in pids:
            argv[index + 1] = "PID"
        elif re.fullmatch(r"alpha-[0-9a-f]{8}", word):
            argv[index] = "alpha-ID"
    return json.dumps(request, separators=(",", ":")) + "\n"


def write_all(fd, data):
    while data:
        written = os.write(fd, data)
        data = data[written:]


def handle_request(listener, root, case_root, script, counters=None):
    if counters is None:
        counters = {}
    conn, _ = listener.accept()
    try:
        line, ancillary, _, _ = conn.recvmsg(1 << 20, socket.CMSG_SPACE(16 * 4))
        peer = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
        peer_pid = struct.unpack("3i", peer)[0]
        while line and not line.endswith(b"\n"):
            more = conn.recv(1 << 20)
            if not more:
                break
            line += more
        fds = []
        for level, kind, data in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                for offset in range(0, len(data), 4):
                    fds.append(int.from_bytes(data[offset:offset + 4], byteorder="little", signed=True))
        if not line:
            for fd in fds:
                os.close(fd)
            return None
        request = json.loads(line)
        argv = request.get("argv", [])
        payloads = []
        for fd in fds[3:]:
            data = b""
            while True:
                chunk = os.read(fd, 1 << 24)
                if not chunk:
                    break
                data += chunk
            if case_root:
                data = data.replace(case_root.encode(), b"CASE")
            data = data.replace(root.encode(), b"ROOT")
            payloads.append(base64.b64encode(data).decode())
        rule = {}
        rule_index = None
        for index, candidate in enumerate(script):
            matches = False
            if "argv" in candidate and candidate["argv"] == argv:
                matches = True
            if "prefix" in candidate and argv[:len(candidate["prefix"])] == candidate["prefix"]:
                matches = True
            if not matches:
                continue
            limit = candidate.get("max_calls")
            if limit is not None and counters.get(index, 0) >= limit:
                continue
            rule = candidate
            rule_index = index
            break
        if rule_index is not None:
            counters[rule_index] = counters.get(rule_index, 0) + 1
        if rule.get("drop"):
            # The daemon closes without an exit status (the unlease transport
            # failure case).
            for fd in fds:
                os.close(fd)
            return {"line": line, "payloads": payloads, "fds": len(fds)}
        gate = rule.get("gate")
        if gate:
            # Hold the reply: touch the marker the signal sender waits for,
            # then wait until it has signalled the client (and touched
            # wait_for) before answering.
            gate_marker = gate["marker"].replace("@CASE@", case_root or root)
            with open(gate_marker, "w", encoding="utf-8") as stream:
                stream.write("seen\n")
            wait_path = gate["wait_for"].replace("@CASE@", case_root or root)
            for _ in range(1000):
                if os.path.exists(wait_path):
                    break
                time.sleep(0.005)
            # The signal sender touched wait_for right after kill(2), so the
            # signal may still be on its way to the client's cancel handler.
            # A cancelled client closes this connection (Go's
            # context.AfterFunc(ctx, conn.Close), daemon.go:1599-1603); waiting
            # for that EOF keeps the reply from racing the signal and being
            # read before the cancellation takes effect.
            conn.setblocking(False)
            deadline = time.time() + 2.0
            while time.time() < deadline:
                try:
                    if conn.recv(1, socket.MSG_PEEK) == b"":
                        break
                except BlockingIOError:
                    pass
                except OSError:
                    break
                time.sleep(0.005)
            conn.setblocking(True)
        for action in rule.get("write", []):
            # Side effects the stand-in manager sees before the reply lands
            # (the scripted unit state and log the release-go failure must read).
            write_path = action["path"].replace("@CASE@", case_root or root)
            os.makedirs(os.path.dirname(write_path), exist_ok=True)
            with open(write_path, "w", encoding="utf-8") as stream:
                stream.write(action["text"])
        output = rule.get("stdout", "")
        if output:
            # The bridge checks the folder lease's pid against its own pid; the
            # recorder answers a request sent by that same process, so the
            # caller's pid from SO_PEERCRED is the pid the reply must carry.
            output = output.replace('"@PEER_PID@"', str(peer_pid))
            write_all(fds[1], output.encode())
        reply = {"exit": rule.get("exit", 0)}
        if rule.get("error"):
            reply["error"] = rule["error"]
        if rule.get("request"):
            reply["request"] = rule["request"]
        if "folder_head" in rule:
            reply["folder_head"] = rule["folder_head"]
        for fd in fds:
            os.close(fd)
        try:
            conn.sendall((json.dumps(reply, separators=(",", ":")) + "\n").encode())
        except OSError:
            pass
        marker = rule.get("marker")
        if marker and counters.get(rule_index) == marker.get("at", 1):
            marker_path = marker["path"].replace("@CASE@", case_root or root)
            with open(marker_path, "w", encoding="utf-8") as stream:
                stream.write("renewed\n")
        return {"line": line, "payloads": payloads, "fds": len(fds)}
    finally:
        conn.close()


def git_fixture(root):
    repo = os.path.join(root, "repo")
    env = {"PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1", "HOME": root, "LC_ALL": "C", "TZ": "UTC",
           "GIT_AUTHOR_NAME": "wscli", "GIT_AUTHOR_EMAIL": "wscli@example.invalid",
           "GIT_COMMITTER_NAME": "wscli", "GIT_COMMITTER_EMAIL": "wscli@example.invalid",
           "GIT_AUTHOR_DATE": "2001-02-03T04:05:06+00:00", "GIT_COMMITTER_DATE": "2001-02-03T04:05:06+00:00"}
    for directory in (repo, os.path.join(root, "gitrepo")):
        os.mkdir(directory)
        for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                     ["git", "commit", "--allow-empty", "-qm", "initial"]):
            subprocess.run(args, cwd=directory, env=env, check=True)
    return repo, env


def fixture_project(root, repo, env, name):
    canonical = os.path.join(root, name + ".git")
    if name == "folder-create-base-submodule":
        module = os.path.join(root, "module")
        os.mkdir(module)
        for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                     ["git", "commit", "--allow-empty", "-qm", "module"]):
            subprocess.run(args, cwd=module, env=env, check=True)
        oid = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=module, env=env, text=True).strip()
        os.makedirs(os.path.join(repo, ".git", "modules"))
        subprocess.run(["git", "clone", "-q", module, os.path.join(repo, ".git", "modules", "sub")], env=env, check=True)
        with open(os.path.join(repo, ".gitmodules"), "w", encoding="utf-8") as stream:
            stream.write('[submodule "sub"]\n\tpath = sub\n')
        subprocess.run(["git", "add", ".gitmodules"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "update-index", "--add", "--cacheinfo", "160000," + oid + ",sub"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "commit", "-qm", "submodule"], cwd=repo, env=env, check=True)
    published = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, env=env, text=True).strip()
    if name != "folder-create-base-equal-published":
        with open(os.path.join(repo, "candidate"), "w", encoding="utf-8") as stream:
            stream.write(name + "\n")
        subprocess.run(["git", "add", "candidate"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "commit", "-qm", "candidate"], cwd=repo, env=env, check=True)
    subprocess.run(["git", "init", "--bare", "-q", canonical], env=env, check=True)
    subprocess.run(["git", "push", "-q", canonical, published + ":refs/heads/published"], cwd=repo, env=env, check=True)
    return canonical


def disk_snapshot(case_root):
    entries = []
    for dirpath, dirnames, filenames in os.walk(case_root):
        dirnames.sort()
        filenames.sort()
        rel = os.path.relpath(dirpath, case_root)
        if rel != ".":
            entries.append(rel + "/")
        for name in filenames:
            entries.append(os.path.relpath(os.path.join(dirpath, name), case_root))
    return sorted(entries)


def run_case(program, cpp, name, args, root, repo, env):
    path = os.path.join(root, name + ".sock")
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    listener.listen(8)
    agent_case = name.startswith("agent-")
    agent_path = os.path.join(root, name + ".agent.sock")
    agent_listener = None
    if agent_case:
        agent_listener = socket.socket(socket.AF_UNIX)
        agent_listener.bind(agent_path)
        agent_listener.listen(8)
    ps_case = name == "ps" or name.startswith("ps-")
    down_case = name == "down" or name.startswith("down-")
    rm_case = name.startswith("rm-")
    logs_case = name.startswith("logs-")
    rc_case = name.startswith("rc-")
    # `up-name-empty-help` predates this harness (recorded with no case
    # directory); keep its golden bytes and treat only the new cases as local.
    up_case = name.startswith("up-name-") and name != "up-name-empty-help"
    local_case = (name.startswith("git-") or name.startswith("overlay-") or
                  name.startswith("cancel-") or
                  logs_case or rm_case or ps_case or down_case or agent_case or rc_case or up_case)
    systemctl_case = logs_case or rm_case or ps_case or down_case or up_case
    config = CASE_CONFIG.get(name, {})
    case_root = os.path.join(root, "cases", name)
    os.makedirs(case_root, exist_ok=True)
    os.makedirs(os.path.join(case_root, "tmp"), exist_ok=True)
    execution_env = {**env, "BUILD_SNAPSHOTTER_CONTROL": path}
    if agent_case:
        execution_env["BUILD_SNAPSHOTTER_AGENT"] = agent_path
    if local_case:
        execution_env.update({"TMPDIR": os.path.join(case_root, "tmp"),
                              "XDG_STATE_HOME": os.path.join(case_root, "state"),
                              "XDG_RUNTIME_DIR": os.path.join(case_root, "run")})
    if systemctl_case or rc_case:
        execution_env["PATH"] = os.path.join(case_root, "bin") + os.pathsep + execution_env["PATH"]
    for key, value in config.get("env", {}).items():
        if value is None:
            execution_env.pop(key, None)
        else:
            execution_env[key] = value.replace("ROOT", case_root) if local_case else value
    if "setup" in config:
        config["setup"](case_root, root, repo)
    if agent_case:
        try:
            os.unlink(os.path.join(repo, ".git", "overlayfs-pipeline-folder-head"))
        except FileNotFoundError:
            pass
    resolved_args = [item.replace("ROOT", case_root).replace("@HARNESS_PID@", str(os.getpid()))
                     for item in args] if local_case else args
    with open(os.path.join(root, "project.yml"), "wb") as project:
        project.write(b"project: alpha\n")
    command = [program]
    if cpp:
        command += ["--program", "workspace", "--"]
    command += resolved_args
    if "self_copy" in config:
        # A copy of the binary with its own bin/bwrap beside it, so
        # workspaceBwrapBin's release candidate is what runs (both engines).
        self_copy = config["self_copy"]
        self_dir = os.path.join(case_root, "self")
        os.makedirs(os.path.join(self_dir, "bin"), exist_ok=True)
        target = os.path.join(self_dir, "workspace")
        shutil.copyfile(program, target)
        os.chmod(target, 0o755)
        script = BWRAP_UP_FIXTURE.replace("@LOG@", shlex.quote(os.path.join(case_root, "bin", "bwrap.log")))
        script = script.replace("@MESSAGE@", shlex.quote(self_copy.get("bwrap_message", "")))
        script = script.replace("@CHECK_EXIT@", str(self_copy.get("bwrap_exit", 0)))
        bwrap_path = os.path.join(self_dir, "bin", "bwrap")
        with open(bwrap_path, "w", encoding="utf-8") as stream:
            stream.write(script)
        os.chmod(bwrap_path, 0o755)
        command = [target] + (["--program", "workspace", "--"] if cpp else []) + resolved_args
    if config.get("wrap"):
        command = list(config["wrap"]) + command
    try:
        received = []
        agent_received = []
        project = name.startswith("folder-create-base-")
        canonical = fixture_project(root, repo, env, name) if project else None
        project_reply = "repo=" + canonical + "\nref=refs/heads/published\n" if project else None
        script = list(config.get("script", []))
        if project:
            script.insert(0, {"prefix": ["project"], "stdout": project_reply})

        counters = {}

        def receive():
            while True:
                got = handle_request(listener, root, case_root if local_case else None, script, counters)
                if got is None:
                    break
                received.append(got)
        receiver = threading.Thread(target=receive)
        receiver.start()
        agent_receiver = None
        if agent_case:
            def receive_agent():
                while True:
                    got = handle_request(agent_listener, root, case_root, script, counters)
                    if got is None:
                        break
                    agent_received.append(got)
            agent_receiver = threading.Thread(target=receive_agent)
            agent_receiver.start()
        cwd = root
        if config.get("cwd") == "repo":
            cwd = repo
        elif config.get("cwd") == "gitrepo":
            cwd = os.path.join(root, "gitrepo")
        elif config.get("cwd") == "case":
            cwd = case_root
        elif name.startswith("folder-"):
            cwd = repo
        process = subprocess.Popen(command, cwd=cwd, env=execution_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        signal_thread = None
        signal_rule = config.get("signal")
        if signal_rule:
            def send_signal():
                file_trigger = "after" in signal_rule
                key = "after" if file_trigger else "after_fifo"
                trigger = signal_rule[key].replace("@CASE@", case_root)
                for _ in range(1200):
                    if process.poll() is not None:
                        return
                    ready = False
                    opened = -1
                    if file_trigger:
                        ready = os.path.exists(trigger)
                    else:
                        try:
                            opened = os.open(trigger, os.O_WRONLY | os.O_NONBLOCK)
                            ready = True
                        except OSError:
                            ready = False
                    if ready:
                        delay = signal_rule.get("delay")
                        if delay:
                            time.sleep(delay)
                        try:
                            os.kill(process.pid, signal_rule["sig"])
                        except ProcessLookupError:
                            pass
                        if opened >= 0:
                            os.close(opened)
                        if signal_rule.get("then_touch"):
                            touch_path = signal_rule["then_touch"].replace("@CASE@", case_root)
                            with open(touch_path, "w", encoding="utf-8") as stream:
                                stream.write("go\n")
                        if signal_rule.get("then_read_fifo"):
                            # Open the receiving end of the fifo the bridge is
                            # blocked writing, so the interrupted open can retry.
                            fifo_path = signal_rule["then_read_fifo"].replace("@CASE@", case_root)
                            time.sleep(0.2)
                            try:
                                fd = os.open(fifo_path, os.O_RDONLY | os.O_NONBLOCK)
                            except OSError:
                                fd = -1
                            if fd >= 0:
                                time.sleep(0.3)
                                try:
                                    os.read(fd, 1 << 16)
                                except BlockingIOError:
                                    pass
                                os.close(fd)
                        return
                    time.sleep(0.005)
                if process.poll() is None:
                    os.kill(process.pid, signal.SIGKILL)
            signal_thread = threading.Thread(target=send_signal)
            signal_thread.start()
        stdout, stderr = process.communicate()
        if signal_thread is not None:
            signal_thread.join()
        if receiver.is_alive():
            wake = socket.socket(socket.AF_UNIX)
            wake.connect(path)
            wake.close()
        receiver.join()
        if agent_receiver is not None:
            if agent_receiver.is_alive():
                wake = socket.socket(socket.AF_UNIX)
                wake.connect(agent_path)
                wake.close()
            agent_receiver.join()
        requests = received or [None]
        final = requests[-1]
        request = None if final is None else normalize_request(final["line"].decode("utf-8", errors="surrogateescape"),
                                                               (process.pid,))
        payloads = [] if final is None else final["payloads"]
        observed = {"exit": process.returncode,
                    "stdout": normalize(stdout.decode("utf-8", errors="surrogateescape"), root,
                                        case_root if local_case else None),
                    "stderr": normalize(stderr.decode("utf-8", errors="surrogateescape"), root,
                                        case_root if local_case else None),
                    "request": request}
        if project or local_case:
            observed["payloads"] = payloads
        if local_case:
            observed["requests"] = [normalize_request(item["line"].decode("utf-8", errors="surrogateescape"),
                                                      (process.pid,))
                                    for item in received]
            observed["disk"] = disk_snapshot(case_root)
        if agent_case:
            observed["agent"] = [
                {"fds": item["fds"],
                 "frame": item["line"].decode("utf-8", errors="surrogateescape"),
                 "payloads": item["payloads"]}
                for item in agent_received]
            head_path = os.path.join(repo, ".git", "overlayfs-pipeline-folder-head")
            if os.path.exists(head_path):
                with open(head_path, "rb") as stream:
                    observed["head_file"] = stream.read().decode("utf-8", errors="surrogateescape")
            else:
                observed["head_file"] = None
        if systemctl_case:
            call_log = os.path.join(case_root, "bin", "systemctl.log")
            text = ""
            if os.path.exists(call_log):
                with open(call_log, "rb") as stream:
                    text = stream.read().decode("utf-8", errors="surrogateescape")
            observed["systemctl"] = normalize(text, root, case_root)
        if rc_case:
            bwrap_log = os.path.join(case_root, "bin", "bwrap.log")
            if os.path.exists(bwrap_log):
                with open(bwrap_log, "rb") as stream:
                    observed["bwrap"] = normalize(
                        stream.read().decode("utf-8", errors="surrogateescape"), root, case_root)
            else:
                observed["bwrap"] = None
            ready_path = os.path.join(case_root, "run", "overlayfs-workspace", "c1.ready")
            if os.path.isfile(ready_path):
                with open(ready_path, "rb") as stream:
                    ready_text = stream.read().decode("utf-8", errors="surrogateescape")
                observed["ready"] = normalize(ready_text.replace(str(process.pid), "PID"), root, case_root)
            else:
                observed["ready"] = None
        if up_case:
            bwrap_log = os.path.join(case_root, "bin", "bwrap.log")
            bwrap_text = ""
            if os.path.exists(bwrap_log):
                with open(bwrap_log, "rb") as stream:
                    bwrap_text = stream.read().decode("utf-8", errors="surrogateescape")
            observed["bwrap"] = normalize(bwrap_text, root, case_root)
            run_log = os.path.join(case_root, "bin", "systemd-run.log")
            if os.path.exists(run_log):
                with open(run_log, "rb") as stream:
                    run_text = stream.read().decode("utf-8", errors="surrogateescape")
                # The ExecStart names the running binary itself and this up's
                # pid; neither may differ between the Go and C++ runs.
                run_text = run_text.replace(program, "SELF")
                run_text = re.sub(r"(argv=<--up-pid>\nargv=<)[0-9]+(>)", r"\1PID\2", run_text)
                observed["systemd_run"] = normalize(run_text, root, case_root)
            record_path = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces", "c1.json")
            if os.path.exists(record_path):
                with open(record_path, "rb") as stream:
                    observed["record"] = normalize(
                        stream.read().decode("utf-8", errors="surrogateescape"), root, case_root)
        return observed
    finally:
        listener.close()
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass
        if agent_listener is not None:
            agent_listener.close()
            try:
                os.unlink(agent_path)
            except FileNotFoundError:
                pass


def record(program, cpp):
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch:
        raise RuntimeError("OVERLAYFS_PIPELINE_SCRATCH is required")
    root = tempfile.mkdtemp(prefix="wscli-", dir=scratch)
    try:
        repo, env = git_fixture(root)
        return {name: run_case(program, cpp, name, args, root, repo, env) for name, args in CASES}
    finally:
        shutil.rmtree(root)


def main():
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--record", metavar="GO")
    action.add_argument("--verify", metavar="CPP")
    parser.add_argument("--golden", required=True)
    ns = parser.parse_args()
    if ns.record:
        with open(ns.golden, "w", encoding="utf-8") as stream:
            json.dump(record(ns.record, False), stream, indent=2, sort_keys=True)
            stream.write("\n")
        return 0
    expected = json.load(open(ns.golden, encoding="utf-8"))
    actual = record(ns.verify, True)
    failed = [name for name in expected if expected[name] != actual.get(name)]
    if failed:
        for name in failed:
            print(f"{name}: expected={expected[name]!r} actual={actual.get(name)!r}")
        return 1
    print(f"wscli Go equality: {len(actual)}/{len(expected)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
