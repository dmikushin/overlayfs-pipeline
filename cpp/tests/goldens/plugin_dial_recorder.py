#!/usr/bin/env python3
# Records the Go cmd/workspaced socket-gate cases used by snapclient_test.cpp.
# Invoke from the repository root with GO111MODULE=on after building a local
# workspaced binary; all state and sockets stay below --root, never /run.

import argparse
import json
import pathlib
import socket
import subprocess
import threading


def run(binary, config, command, root):
    completed = subprocess.run([binary, command, '-config', str(config)], text=True, capture_output=True)
    if completed.returncode != 1:
        raise RuntimeError(f'{command}: exit {completed.returncode}, expected 1')
    marker = str(root / 's' / 'plugin.sock')
    line = completed.stderr
    start = line.index('msg="') + len('msg="')
    end = line.index('" component=', start)
    return line[start:end].replace(marker, '<socket>')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--workspaced', required=True)
    parser.add_argument('--root', required=True)
    parser.add_argument('--output', required=True)
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    (root / 's').mkdir(parents=True, exist_ok=True)
    for name in ('root', 'state', 'view', 'projects'):
        (root / name).mkdir(exist_ok=True)
    socket_path = root / 's' / 'plugin.sock'
    config = root / 'config.json'
    config.write_text(json.dumps({'root': str(root / 'root'), 'socket': str(socket_path), 'state': str(root / 'state'),
        'view': str(root / 'view'), 'control': str(root / 's' / 'control.sock'), 'projects': str(root / 'projects'),
        'log_file': str(root / 'audit.jsonl'), 'user_quota': 'off', 'min_free_bytes': 0, 'max_backend_bytes': 0,
        'project_paths': [str(root / 'source')], 'log_max_bytes': 4096, 'log_keep': 1, 'checkpoint_depth': 2,
        'maintenance_every': 1, 'maintenance_min_interval_seconds': 0, 'lock_timeout_seconds': 1,
        'publication_wait_seconds': 1, 'max_clients': 1, 'sweep_timeout_seconds': 1, 'reap_interval_seconds': 1,
        'request_timeout_seconds': 1, 'cleanup_timeout_seconds': 1, 'readonly_plugin_timeout_seconds': 1}) + '\n')
    records = {}
    records['missing'] = run(args.workspaced, config, 'list', root)
    socket_path.write_text('stale')
    records['stale-file'] = run(args.workspaced, config, 'list', root)
    socket_path.unlink()
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(str(socket_path)); listener.listen()
    held = []
    def accept_silently():
        connection, _ = listener.accept()
        held.append(connection)
        connection.recv(4096)
    threading.Thread(target=accept_silently, daemon=True).start()
    records['silent'] = run(args.workspaced, config, 'list', root)
    listener.close()
    socket_path.unlink()
    for name, reply in [('close-no-reply', b''), ('partial-then-close', b'notfo')]:
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        listener.bind(str(socket_path)); listener.listen()
        def close_after_reply(reply=reply):
            connection, _ = listener.accept()
            connection.recv(4096)
            if reply:
                connection.sendall(reply)
            connection.close()
        threading.Thread(target=close_after_reply, daemon=True).start()
        records[name] = run(args.workspaced, config, 'list', root)
        listener.close()
        socket_path.unlink()
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(str(socket_path)); listener.listen()
    def long_reply():
        connection, _ = listener.accept()
        connection.recv(4096)
        connection.sendall(b'x' * 4000 + b'\n')
        connection.close()
    threading.Thread(target=long_reply, daemon=True).start()
    records['long-reply'] = run(args.workspaced, config, 'list', root)
    listener.close()
    socket_path.unlink()
    pathlib.Path(args.output).write_text(json.dumps(records, indent=2, sort_keys=True) + '\n')


if __name__ == '__main__':
    main()
