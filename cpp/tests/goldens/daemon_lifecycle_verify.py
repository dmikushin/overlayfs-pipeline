#!/usr/bin/env python3
"""Run the Go and C++ daemon lifecycle on identical disposable fixtures."""

import ctypes
import json
import os
import pathlib
import select
import shutil
import signal
import socket
import stat
import subprocess
import sys
import time

PR_SET_PDEATHSIG = 1


def die_with_parent():
    if ctypes.CDLL(None).prctl(PR_SET_PDEATHSIG, signal.SIGTERM) != 0:
        os._exit(127)
    if os.getppid() == 1:
        os._exit(127)


def wait_for_lifecycle(sock, process, pid_path, label):
    messages = []
    deadline = time.monotonic() + 15
    while len(messages) != 2 or not pid_path.exists():
        if process.poll() is not None:
            raise RuntimeError(f'{label} exited before ready: {process.returncode}')
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise RuntimeError(f'{label} did not become ready within 15 seconds')
        readable, _, _ = select.select([sock], [], [], min(0.05, remaining))
        if not readable:
            continue
        data, ancillary, _, _ = sock.recvmsg(256, socket.CMSG_SPACE(4))
        text = data.decode()
        messages.append(text)
        if text == 'BARRIER=1':
            for level, kind, payload in ancillary:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    os.close(int.from_bytes(payload[:4], sys.byteorder, signed=True))
    return messages


def mode(path):
    return stat.S_IMODE(path.stat().st_mode)


def run_daemon(kind, binary, go_binary, fixture):
    root = fixture / kind
    # The plugin socket lives here, and the daemon refuses a socket directory that is not 0700.
    root.mkdir(mode=0o700, parents=True)
    config = root / 'config.json'
    control = root / 'control.sock'
    plugin = root / 'plugin.sock'
    state = root / 'state'
    notify = root / 'notify.sock'
    init = [str(go_binary), 'init', '-config', str(config), '-root', str(root / 'root'), '-socket', str(plugin),
            '-state', str(state), '-view', str(root / 'view'), '-projects', str(root / 'projects'),
            '-project-path', str(root), '-control', str(control), '-log-file', str(root / 'audit.jsonl'),
            '-user-quota', 'off', '-min-free-bytes', '0', '-line-max-bytes', '1024', '-request-timeout', '1',
            '-cleanup-timeout', '1', '-readonly-plugin-timeout', '5', '-reap-interval', '3600',
            '-maintenance-interval', '3600', '-maintenance-min-interval', '3600', '-max-clients', '1',
            '-max-clients-per-uid', '1', '-read-only-clients', '1']
    subprocess.run(init, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    receiver = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    receiver.bind(str(notify))
    stderr = open(root / 'daemon.stderr', 'w', encoding='utf-8')
    env = os.environ | {'NOTIFY_SOCKET': str(notify)}
    argv = [str(go_binary), 'daemon', '-config', str(config)] if kind == 'go' else [str(binary), '--control', str(control), '--config', str(config)]
    process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=stderr, env=env, preexec_fn=die_with_parent)
    pid_path = pathlib.Path(str(control) + '.pid')
    record_path = state / 'daemon.json'
    try:
        messages = wait_for_lifecycle(receiver, process, pid_path, kind)
        record = json.loads(record_path.read_text())
        before = {'notifications': messages, 'daemon_record_keys': list(record), 'daemon_record_mode': mode(record_path),
                  'pid_file_mode': mode(pid_path), 'pid_file_suffix': '\n' if pid_path.read_text().endswith('\n') else '',
                  'record_release': record['release'], 'record_pid_is_daemon': record['pid'] == process.pid}
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=15)
        return {'before': before, 'after_stop': {'daemon_record': record_path.exists(), 'pid_file': pid_path.exists(),
                                                  'control_socket': control.exists()}}
    finally:
        receiver.close()
        stderr.close()
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
            process.wait(timeout=15)


def main():
    if len(sys.argv) != 6:
        raise SystemExit('usage: daemon_lifecycle_verify.py GO_BINARY CPP_BINARY GOLDEN WORKDIR REPO')
    go_binary, cpp_binary, golden_path, workdir, repo = map(pathlib.Path, sys.argv[1:])
    expected = json.loads(golden_path.read_text())
    shutil.rmtree(workdir, ignore_errors=True)
    workdir.mkdir(parents=True)
    go_output = workdir / 'workspaced'
    env = os.environ | {'GO111MODULE': 'on', 'GOCACHE': str(workdir / 'gocache')}
    subprocess.run(['/usr/bin/go', 'build', '-o', str(go_output), './cmd/workspaced'], cwd=repo, env=env, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    observed = {}
    for kind, binary in (('go', go_output), ('cpp', cpp_binary)):
        result = run_daemon(kind, binary, go_output, workdir / 'fixtures')
        if not result['before'].pop('record_pid_is_daemon'):
            raise AssertionError(f'{kind} daemon record does not name its process')
        observed[kind] = result
        golden = {'before': {key: value for key, value in expected.items() if key != 'after_stop'},
                  'after_stop': expected['after_stop']}
        normalized = {'before': dict(result['before']), 'after_stop': result['after_stop']}
        normalized['before'].pop('record_release')
        if normalized != golden:
            raise AssertionError(f'{kind} lifecycle differs from Go golden: {json.dumps(result, sort_keys=True)}')
    if observed['cpp']['before']['record_release'] != observed['go']['before']['record_release']:
        raise AssertionError(f'C++ release differs from Go: {json.dumps(observed, sort_keys=True)}')
    for result in observed.values():
        result['before'].pop('record_release')
    if observed['cpp'] != observed['go']:
        raise AssertionError(f'C++ lifecycle differs from Go: {json.dumps(observed, sort_keys=True)}')


if __name__ == '__main__':
    main()
