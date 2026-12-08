#!/usr/bin/env python3
"""fd_mapper.py SOCKET: listen on the unix SOCKET, receive one descriptor (SCM_RIGHTS),
mmap it shared (libc mmap: no dup of the descriptor stays), close it, write 'mapped PID\\n'
back, then sleep until killed. Run as another uid, it holds a mapping of a file it
could never have opened, and no descriptor."""
import ctypes, os, socket, sys, time
path = sys.argv[1]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path)
os.chmod(path, 0o777)
s.listen(1)
conn, _ = s.accept()
msg, fds, _, _ = socket.recv_fds(conn, 16, 1)
c = ctypes.CDLL(None)
c.mmap.restype = ctypes.c_void_p
c.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
addr = c.mmap(None, 4096, 3, 1, fds[0], 0)
os.close(fds[0])
conn.sendall(f'mapped {os.getpid()}\n'.encode() if addr not in (None, ctypes.c_void_p(-1).value) else b'failed\n')
os.chdir('/')
time.sleep(3600)
