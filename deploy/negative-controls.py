#!/usr/bin/env python3
"""negative-controls.py WORKDIR [NAME...] -- remove one protection at a time and
show that the integration scenario guarding it fails.

Each mutant is `git archive HEAD` of this repository unpacked into
WORKDIR/<name>, with one exact source edit (refused if the text is not found),
built, and run with integration_test.py -k on the named scenarios. A control
holds when at least one of its scenarios FAILS. Mutants run in parallel.
"""
import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

MUTANTS = {
    # name: (file, old text, new text, scenarios)
    'no_store_overmount': ('main.go', '\tif err := isolate.apply(); err != nil {', '\tif err := error(nil); err != nil {',
                           ['build_isolation', 'daemon_project']),
    'no_projects_readonly': ('isolation.go', '\t\tiso.ReadOnly = []string{c.Projects}', '',
                             ['build_isolation']),
    'no_socket_dir_hidden': ('isolation.go', 'hidden := []string{c.Root, c.State, filepath.Dir(c.Socket)}',
                             'hidden := []string{c.Root, c.State}', ['build_isolation']),
    'no_log_dir_hidden': ('isolation.go', '\t\thidden = append(hidden, filepath.Dir(c.LogFile))', '',
                          ['build_isolation']),
    'no_hangup_handling': ('daemon.go', '\tcase <-hangup:\n\t\tlog.Warn("client hung up; terminating its command", "argv", req.Argv, "child", cmd.Process.Pid)\n\t\tterminate(cfg, cmd, done)\n',
                           '', ['daemon_project']),
    'hangup_signals_child_only': ('daemon.go', '\t_ = unix.Kill(-cmd.Process.Pid, unix.SIGTERM)', '\t_ = unix.Kill(cmd.Process.Pid, unix.SIGTERM)',
                                  ['daemon_project']),
    'no_allow_list': ('daemon.go', '\tif !slices.Contains(clientCommands, argv[0]) {', '\tif _ = slices.Contains(clientCommands, argv[0]); false {',
                      ['daemon_project']),
    'no_config_flag_refusal': ('daemon.go', '\tif flagBefore(argv[1:], "config") {', '\tif false {',
                               ['daemon_project']),
    'no_everything_refusal': ('daemon.go', '\tif argv[0] == "sweep" && flagBefore(argv[1:], "everything") {', '\tif false {',
                              ['daemon_project']),
    'no_extra_fd_limit': ('daemon.go', '\tif extra > 1 || (extra == 1 && argv[0] != "land") {', '\tif false {',
                          ['daemon_project']),
    'no_empty_file_refusal': ('overlay-land.sh', 'if [[ -n $emptied ]]; then', 'if false; then',
                              ['daemon_project']),
    'no_client_mirror': ('project.go', '\t\terr = mirror.Run()', '\t\terr = nil',
                         ['daemon_project']),
    'no_warm_chmod': ('overlay-land.sh', '    chmod 0700 "$warm"\n', '', ['daemon_project']),
    'no_thin_pack': ('project.go', '\tif objectsFD >= 0 {', '\tif false {',
                     ['daemon_project']),
}


def run(name, work, src, binary_dir):
    file, old, new, scenarios = MUTANTS[name]
    tree = work / name
    subprocess.run(['rm', '-rf', tree], check=True)
    tree.mkdir(parents=True)
    subprocess.run(f'git -C {src} archive HEAD | tar -x -C {tree}', shell=True, check=True)
    path = tree / file
    text = path.read_text()
    if old not in text:
        return name, 'ERROR', f'text to remove not found in {file}'
    path.write_text(text.replace(old, new, 1))
    log = work / f'{name}.log'
    with open(log, 'w') as out:
        build = subprocess.run(['go', 'build', '-o', tree / 'bs', '.'], cwd=tree, stdout=out, stderr=out,
                               env=dict(os.environ, GO111MODULE='on'))
        if build.returncode:
            return name, 'ERROR', f'build failed, see {log}'
        failed = []
        for scenario in scenarios:
            r = subprocess.run([sys.executable, tree / 'integration_test.py', tree / 'bs', '-k', scenario], cwd=tree,
                               stdout=out, stderr=subprocess.STDOUT)
            if r.returncode:
                failed.append(scenario)
    if failed:
        return name, 'HOLDS', f'failing without it: {" ".join(failed)} (log {log})'
    return name, 'NOT SHOWN', f'all of {" ".join(scenarios)} pass without it (log {log})'


def main():
    work = Path(sys.argv[1]).resolve()
    names = sys.argv[2:] or list(MUTANTS)
    src = Path(__file__).resolve().parent.parent
    work.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(len(names)) as pool:
        results = list(pool.map(lambda n: run(n, work, src, None), names))
    for name, verdict, detail in results:
        print(f'{verdict:9} {name}: {detail}')
    held = sum(v == 'HOLDS' for _, v, _ in results)
    print(f'total={len(results)} held={held} not_held={len(results) - held}')
    sys.exit(0 if held == len(results) else 1)


main()
