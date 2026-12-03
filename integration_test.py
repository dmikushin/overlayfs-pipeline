#!/usr/bin/env python3
import os
from pathlib import Path
import subprocess
import sys
import tempfile


binary = Path(sys.argv[1]).resolve(strict=True)
with tempfile.TemporaryDirectory(prefix="bs-", dir="/dev/shm") as tmp:
    root = Path(tmp)
    view = root / "view"
    view.mkdir()
    socket = root / "plugin.sock"
    daemon_socket = root / "ctr.sock"
    state = root / "state"
    env = dict(os.environ, CCACHE_DIR=str(root / "cache"), CCACHE_CONFIGPATH=str(root / "ccache.conf"))
    (root / "ccache.conf").touch()
    config = root / "containerd.toml"
    config.write_text(f'''version = 3
root = "{root}/ctr-root"
state = "{root}/ctr-state"
disabled_plugins = ["io.containerd.cri.v1.images", "io.containerd.cri.v1.runtime", "io.containerd.grpc.v1.cri"]
[grpc]
  address = "{daemon_socket}"
[proxy_plugins.build-overlay]
  type = "snapshot"
  address = "{socket}"
''')

    def cli(*args, background=False, **kwargs):
        cmd = [binary, *args]
        if background:
            return subprocess.Popen(cmd, env=env, **kwargs)
        return subprocess.run(cmd, env=env, text=True, capture_output=True, **kwargs)

    def build(script, *flags, background=False, **kwargs):
        return cli("run", "-socket", socket, "-state", state, "-path", view, *flags,
                   "--", "sh", "-ec", script, background=background, **kwargs)

    def good(result):
        assert result.returncode == 0, (result.stdout, result.stderr)
        return result.stdout

    def head():
        return good(cli("head", "-state", state)).strip()

    def stats():
        raw = subprocess.check_output(["ccache", "--print-stats"], env=env, text=True)
        return dict((key, int(value)) for key, value in map(str.split, raw.splitlines()))

    def ready(path, process):
        # Bound startup rather than retry a failed daemon.
        import time
        deadline = time.monotonic() + 3
        while not path.is_socket():
            assert process.poll() is None, f"service exited: {process.returncode}"
            assert time.monotonic() < deadline, f"service did not bind {path}"
            time.sleep(0.01)

    with subprocess.Popen([binary, "serve", "-root", root / "backend", "-socket", socket]) as plugin:
        try:
            ready(socket, plugin)
            if '--containerd' in sys.argv[2:]:
                with subprocess.Popen(["containerd", "--config", config], stdout=subprocess.DEVNULL) as daemon:
                    try:
                        ready(daemon_socket, daemon)
                        out = subprocess.check_output(["ctr", "--address", daemon_socket, "plugins", "ls"], text=True)
                        assert any("build-overlay" in line and line.split()[-1] == "ok" for line in out.splitlines()), out
                        subprocess.run(["ctr", "--address", daemon_socket, "snapshots", "--snapshotter", "build-overlay", "ls"], check=True)
                    finally:
                        daemon.terminate()
            good(build('''
                printf '%s\n' 'cmake_minimum_required(VERSION 3.24)' 'project(probe C)' 'add_executable(check main.c value.c)' > CMakeLists.txt
                printf '%s\n' 'int value(void); int main(void) { return value(); }' > main.c
                printf '%s\n' 'int value(void) { return 0; }' > value.c
                printf 'delete me' > obsolete
                cmake -G Ninja -S . -B build -DCMAKE_C_COMPILER_LAUNCHER=ccache
                ninja -C build
                ./build/check
            ''', "-publish"))
            old = head()
            assert old
            noop = 'ninja -C build && ./build/check && test -f obsolete'
            before = stats()
            assert 'no work to do' in good(build(noop))
            assert stats() == before
            print('PASS: CMake/Ninja no-op; zero compiler calls', flush=True)
            edit = 'printf "%s\\n" "int value(void) { return 7; }" > value.c; ninja -C build -v; rc=0; ./build/check || rc=$?; test "$rc" = 7'
            out = good(build(edit))
            assert 'value.c' in out and ' -c ' + str(view / 'main.c') not in out
            before = stats()
            good(build(edit))
            after = stats()
            assert after['direct_cache_hit'] == before['direct_cache_hit'] + 1
            assert after['cache_miss'] == before['cache_miss']
            print('PASS: identical edit yields one direct ccache hit', flush=True)
            broken = build("printf 'not valid C' > value.c; ninja -C build", '-publish', background=True)
            try:
                good(build(edit))
                assert broken.wait() != 0
                assert head() == old, 'failed build changed publication head'
            finally:
                if broken.poll() is None:
                    broken.terminate()
                    broken.wait()
            print('PASS: independent compile failure', flush=True)
            # Pipe handshake holds a stale candidate mounted while another publishes.
            stale = build('printf "ready\\n"; read -r release; test -f obsolete; ./build/check',
                          '-publish', background=True, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                import select
                assert select.select([stale.stdout], [], [], 3)[0], 'candidate did not reach handshake'
                assert stale.stdout.readline().strip() == 'ready'
                good(build(edit + '; rm obsolete', '-publish'))
                new = head()
                assert new != old
                _, err = stale.communicate('continue\n', timeout=3)
                assert stale.returncode != 0 and 'stale generation' in err, err
                assert head() == new
                rejected = err.split(' was not published', 1)[0].rsplit('"', 2)[1]
                assert rejected not in good(cli('list', '-socket', socket)), err
            finally:
                if stale.poll() is None:
                    stale.terminate()
                    stale.wait()
            before = stats()
            probe = 'ninja -C build; rc=0; ./build/check || rc=$?; test "$rc" = 7; test ! -e obsolete'
            assert 'no work to do' in good(build(probe))
            assert stats() == before
            assert 'no work to do' in good(build(noop, '-generation', old))
            # Only the initial snapshot owns unchanged source and object files.
            layers = list((root / 'backend/snapshots').glob('*/fs'))
            assert sum((layer / 'main.c').exists() for layer in layers) == 1
            assert sum((layer / 'build/CMakeFiles/check.dir/main.c.o').exists() for layer in layers) == 1
            print('PASS: promoted delta retains warm objects, whiteout and old generation; stale publisher rejected', flush=True)

            # The next run at the production threshold must flatten the merged
            # view, preserving both whiteouts and Ninja's ready objects.
            parent = new
            for i in range(22):
                name = f'git-test-{i}'
                good(build('true', '-generation', parent, '-commit', name))
                parent = name
            before = stats()
            compacted = build(probe, '-generation', parent)
            assert 'no work to do' in good(compacted)
            assert 'compacted' in compacted.stderr, compacted.stderr
            reused = build(probe, '-generation', parent)
            assert 'no work to do' in good(reused)
            assert 'compacted' not in reused.stderr
            assert stats() == before
            assert head() == new
            assert 'no work to do' in good(build(noop, '-generation', old))
            print('PASS: automatic checkpoint at 24 layers; repeat reuses checkpoint and warm objects', flush=True)

            collision = build('echo duplicate-command-ran', '-generation', parent, '-commit', parent)
            assert collision.returncode != 0 and 'already exists' in collision.stderr
            assert 'duplicate-command-ran' not in collision.stdout
            inventory = good(cli('list', '-socket', socket))
            missing = cli('sweep', '-socket', socket, '-apply', 'missing-root')
            assert missing.returncode != 0 and good(cli('list', '-socket', socket)) == inventory
            good(cli('sweep', '-socket', socket, '-apply', new, 'flat-' + parent))
            kept = good(cli('list', '-socket', socket))
            assert f'\n{parent}\t' not in '\n' + kept
            assert 'no work to do' in good(build(probe, '-generation', parent))
            print('PASS: duplicate skips build; sweep protects roots and reclaims old layers', flush=True)

            # Kill only the client we started. The pipe stays open while any
            # descendant is still running, so EOF proves namespace teardown.
            before = set(good(cli('list', '-socket', socket)).splitlines())
            client = build('printf "ready\\n"; read -r release', '-generation', parent,
                           background=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
            try:
                assert select.select([client.stdout], [], [], 3)[0], 'cancel probe did not start'
                assert client.stdout.readline().strip() == 'ready'
                active, = set(good(cli('list', '-socket', socket)).splitlines()) - before
                key, kind, _ = active.split('\t')
                assert kind == 'Active'
                removal = cli('remove', '-socket', socket, key)
                assert removal.returncode != 0 and 'refuses non-committed' in removal.stderr
                assert client.poll() is None
                sweep = ('sweep', '-socket', socket, '-state', state, '-apply', new, 'flat-' + parent)
                good(cli(*sweep))
                assert active in good(cli('list', '-socket', socket)).splitlines()
                assert client.poll() is None
                client.kill()
                client.wait()
                assert select.select([client.stdout], [], [], 3)[0], 'namespace survived client SIGKILL'
                assert client.stdout.read() == ''
                # SIGKILL cannot run client cleanup. An unguarded remove must
                # still reject the record; do not confuse EOF with GC proof.
                removal = cli('remove', '-socket', socket, key)
                assert removal.returncode != 0 and 'refuses non-committed' in removal.stderr
                assert set(good(cli('list', '-socket', socket)).splitlines()) == before | {active}
                good(cli(*sweep))
                assert set(good(cli('list', '-socket', socket)).splitlines()) == before
            finally:
                client.stdin.close()
                if client.poll() is None:
                    client.terminate()
                    client.wait()
            print('PASS: client SIGKILL terminates the mounted command; remove refuses live and abandoned active records', flush=True)

            # Exercise the standalone publication mode, not only git-* names.
            # The old client stopped permanently after the 34th generation.
            compactions = 0
            for _ in range(35):
                published = build(probe, '-publish')
                assert 'no work to do' in good(published)
                compactions += 'compacted' in published.stderr
            assert compactions > 0
            assert 'no work to do' in good(build(probe))
            print('PASS: standalone publication crosses the old 34-generation limit', flush=True)
        finally:
            plugin.terminate()
