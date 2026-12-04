#!/usr/bin/env python3
"""control-request.py SOCKET ARG... -- send one raw request to a pipeline daemon.

Sends {"argv": [ARG...]} with /dev/null as stdin, stdout and stderr, bypassing
the CLI's own routing (which would run non-client commands locally), and
prints the daemon's reply line. Used to prove the daemon's allow-list.
"""
import json
import os
import socket
import sys

with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock, open(os.devnull, 'r+b') as null:
    sock.connect(sys.argv[1])
    socket.send_fds(sock, [json.dumps({'argv': sys.argv[2:]}).encode() + b'\n'], [null.fileno()] * 3)
    print(sock.makefile().readline().strip())
