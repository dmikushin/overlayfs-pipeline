# Runs worktree.py client with one injected timing point (PROBE_MODE):
#  unimport_race: an agent write lands in the worktree right after unimport's
#                 change check (simulated at the holder scan that follows it).
#  kill_after_mount: SIGKILL right after the import mounted the new stack at the
#                 worktree path, after an agent wrote into it (phase 'mounting').
import os, sys
sys.path.insert(0, os.environ['WT_DIR'])
import worktree as w
mode = os.environ['PROBE_MODE']
# The import's own private mountpoints (adapted for round 3: the new stack is
# verified on .final before the worktree path is exposed).
PRIVATE = ('.verify', '.final', '.frozen')
if mode == 'unimport_race':
    orig = w.Client.in_use
    def holders(self, path, *args):
        if os.path.basename(os.path.dirname(path)) != 'uppers':  # the worktree, not the upper
            with open(os.path.join(path, 'race_write.txt'), 'w') as f:
                f.write('agent work after the check\n')
        return orig(self, path, *args)
    w.Client.in_use = holders
elif mode == 'kill_after_mount':
    orig = w.Client.mount
    def mount(self, mp, lowers, upper):
        r = orig(self, mp, lowers, upper)
        if not mp.endswith(PRIVATE):
            with open(os.path.join(mp, 'agent_after_swap.txt'), 'w') as f:
                f.write('agent work on the new stack\n')
            os.kill(os.getpid(), 9)
        return r
    w.Client.mount = mount
elif mode == 'write_after_mount':
    # An agent write through the new stack while the import compares it.
    orig = w.Client.mount
    def mount(self, mp, lowers, upper):
        r = orig(self, mp, lowers, upper)
        if not mp.endswith(PRIVATE):
            with open(os.path.join(mp, 'agent_after_swap.txt'), 'w') as f:
                f.write('agent work on the new stack\n')
        return r
    w.Client.mount = mount
elif mode == 'write_while_unmounted':
    # An agent write by absolute path while nothing is mounted at the worktree.
    orig = w.Client.mount_frozen
    def mount_frozen(self, j, at):
        with open(os.path.join(j['worktree'], 'agent_while_frozen.txt'), 'w') as f:
            f.write('agent work while unmounted\n')
        return orig(self, j, at)
    w.Client.mount_frozen = mount_frozen
elif mode == 'prune_after_add':
    # Another client's `git worktree prune` after `git worktree add`, while
    # the worktree's .git is already moved into the upper and the overlay is
    # not mounted yet (review2_concurrency under load).
    import subprocess
    orig = w.Client.mount
    def mount(self, mp, lowers, upper):
        if not mp.endswith(PRIVATE):
            subprocess.run(['git', '-C', self.repo, 'worktree', 'prune'], check=True)
        return orig(self, mp, lowers, upper)
    w.Client.mount = mount
elif mode == 'prune_after_undelete_add':
    # Same race for `undelete --discarded`: a prune right after its
    # `git worktree add` (before the mount) must not drop the registration;
    # the undelete's add must be locked (as create's is).
    import subprocess
    orig_add = w.Client.git
    def git(self, *args, **kw):
        r = orig_add(self, *args, **kw)
        if args[:3] == ('worktree', 'add', '--no-checkout') and args[3] == '--detach':
            subprocess.run(['git', '-C', self.repo, 'worktree', 'prune'], check=True)
        return r
    w.Client.git = git
sys.exit(w.client_main(sys.argv[1:]))
