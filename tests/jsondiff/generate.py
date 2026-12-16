#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate deterministic JSON decoder inputs as base64 JSONL records."""
import base64
import random
from pathlib import Path

OUT = Path(__file__).with_name("corpus.jsonl")
rng = random.Random(0x4A534F4E)
fields = ["root", "socket", "state", "view", "log_file", "previous_log_file", "log_max_bytes", "log_keep", "migrations_log_max_bytes", "service_memory_max_bytes", "line_max_bytes", "checkpoint_depth", "min_free_bytes", "default_reservation_bytes", "default_worktree_reservation_bytes", "max_backend_bytes", "user_quota", "maintenance_every", "maintenance_min_interval_seconds", "maintenance_interval_seconds", "lock_timeout_seconds", "publication_wait_seconds", "cleanup_timeout_seconds", "protect", "projects", "control", "project_paths", "shadow_root", "folders", "fuse_overlayfs", "max_clients", "max_clients_per_uid", "read_only_clients", "request_timeout_seconds", "reap_interval_seconds", "sweep_timeout_seconds", "readonly_plugin_timeout_seconds", "restore_timeout_seconds", "quota_bytes"]
strings = ["root", "socket", "state", "view", "log_file", "previous_log_file", "user_quota", "projects", "control", "shadow_root"]
arrays = ["protect", "project_paths", "folders", "fuse_overlayfs"]
numbers = [x for x in fields if x not in strings + arrays]
nums = [b"0", b"-0", b"1", b"-1", b"1.0", b"1e2", b"1E-2", b"9223372036854775807", b"9223372036854775808", b"18446744073709551615", b"18446744073709551616"]
vals = [b"null", b"true", b"false", b"[]", b"{}", b'"x"'] + nums
cases = [b"", b" \t\r\n", b"\xef\xbb\xbf{}", b"{} trailing", b"{", b"[", b"{\"x\":}", b"01", b"1.", b"1e", b"--1", b"\x80", b'"\xc0\x80"', b'"\xed\xa0\x80"', b'"\xf4\x90\x80\x80"', b'"\xe2\x82"', b'"\x80"', b'"\\uD800"', b'"\\uDC00"', b'"\\uD83D\\uDE00"']
fsread_values = [b"null", b"{}", b'{"log_keep":9223372036854775808}', b'{"min_free_bytes":18446744073709551616}', b'{"state":"\\xff"}', b'{"log_file":"\\u200b\\u2028"}', b'{"root":"\xff"}']
for group in [b"config", b"format", b"FORMAT", b"\\u200b\\u2028", b"\\udbff\\udfff"]:
    for config in fsread_values:
        cases.append(b'{"GROUP":"' + group + b'","CONFIG_PATH":"x","CONFIG":' + config + b"}")
for key in [b"group", b"GROUP", b"GrOuP", b"config_path", b"CONFIG_PATH", b"config", b"CONFIG"]:
    for value in fsread_values + [b'"\xff"', b'"\\u0080\\u200b\\u2028\\ufffe"']:
        cases.append(b'{"' + key + b'":' + value + b"}")
for field in fields:
    for value in vals:
        cases.append(b'{"' + field.encode() + b'":' + value + b"}")
    cases.append(b'{"' + field.encode() + b'":null,"' + field.encode() + b'":"last"}')
    cases.append(b'{"' + field.upper().encode() + b'":"upper","' + field.encode() + b'":"lower"}')
for key in [b"\xc5\xbfocket", b"\xe2\x84\xaAeep_timeout_seconds", b"\xffroot"]:
    cases.append(b'{"' + key + b'":"x"}')
# fs-read accepts both supported groups and preserves Config's raw JSON token.
# These 200 successful requests deliberately vary Config fields, JSON escapes,
# duplicate/case-folded keys, and invalid UTF-8 bytes inside string values.
for group in [b"config", b"format"]:
    for i in range(120):
        raw = b'{"root":"/r\\u%04x","socket":"s%d","log_keep":%d,"project_paths":["/p%d","\\u2028\\u200b"],"fuse_overlayfs":"f%d"}' % (
            0x20 + (i % 0x5f), i, i, i, i)
        if i % 10 == 0:
            raw = b'{"root":"bad-\xff-%d","log_file":"\\u0000","folders":["x\\n%d"]}' % (i, i)
        elif i % 10 == 1:
            raw = b'{"ROOT":"upper%d","root":"lower\\u2028%d","user_quota":"auto"}' % (i, i)
        cases.append(b'{"group":"' + group + b'","config_path":"/cfg\\u%04x","config":' % (0x80 + i) + raw + b'}')
for depth in [9999, 10000, 10001]:
    cases.append(b"[" * depth + b"0" + b"]" * depth)
while len(cases) < 5000:
    pairs = []
    for _ in range(rng.randrange(1, 8)):
        field = rng.choice(fields).encode()
        if rng.randrange(5) == 0:
            field = bytes(c - 32 if 97 <= c <= 122 and rng.randrange(2) else c for c in field)
        pairs.append(b'"' + field + b'":' + rng.choice(vals))
    cases.append(b"{" + b",".join(pairs) + b"}")
assert len(cases) == 5000
OUT.write_text("".join(base64.b64encode(case).decode() + "\n" for case in cases), encoding="ascii")
