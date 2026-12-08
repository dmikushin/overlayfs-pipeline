#!/usr/bin/env python3
"""Negative controls of the folder acceptance: each mutant removes one mechanism from a copy of the
tree, and the acceptance check that names the mechanism must FAIL.

usage: folder_mutants.py RUNNER [NAME...]

RUNNER is a script `RUNNER LOGNAME ARGS...` that builds the tree named by $FOLDER_SRC into
$FOLDER_TREE and runs tests/folder_acceptance.py ARGS (slices/folder/run.sh). The S2 mutants are
applied on top of BASE_S2 (default: the tree without max_upper_bytes, whose fork defect would
otherwise mask them; see logs/repro_recreate_ebadf.log). Prints one line per mutant and
`mutants total= held=`.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = "/dev/shm/slice-folder/mutants"

# name: (file, old, new, acceptance args, check that must fail)
MUTANTS = {
    "no_squash": ("folder.go", '"squash_to_uid=" + strconv.Itoa(r.OwnerUID), "squash_to_gid=" + strconv.Itoa(r.OwnerGID),', "",
                  ["--only", "s1"], "s1_owner_existing_file"),
    "no_lockfile": ("folder.go", '"lockfile=" + r.lock(), ', "", ["--only", "s1"], "s1_second_writer_refused"),
    "no_cap": ("folder.go", ', "max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10)', "", ["--only", "s1"], "s1_cap_enforced"),
    "no_acl": ("folder.go", 'exec.Command("setfacl", "-m", fmt.Sprintf("u:%d:x", r.OwnerUID), r.Parent)',
               'exec.Command("chmod", "0755", r.Parent)', ["--only", "s1"], "s1_parent_owner_only"),
    "release_keeps_store": ("folder.go", "if err := os.RemoveAll(r.Store); err != nil {", "if err := error(nil); err != nil {", ["--only", "s1"], "s1_release"),
    "head_is_w": ("folder_rechain.py", 'm = g("commit-tree", new_tree, "-p", head, "-p", o.new_base,',
                  'm = g("commit-tree", t_tree, "-p", w, "-p", o.new_base,', ["--only", "s2"], "s2_rechain1_edit_uncommitted"),
    "keep_lower_identical": ("folder_rechain.py", "if q is not None and same_file(os.path.join(o.upper, p), q):", "if False:",
                             ["--only", "s2"], "s2_rechain1_rebuilds_exactly_what_changed"),
    "keep_ignored": ("folder_rechain.py", "        for p in ignored:\n            os.unlink(os.path.join(o.upper, p))",
                     "        for p in []:\n            pass", ["--only", "s2"], "s2_rechain1_rebuilds_exactly_what_changed"),
    "no_touch": ("folder_rechain.py", "        os.utime(os.path.join(o.upper, p), (now, now), follow_symlinks=False)", "        pass",
                 ["--only", "s2"], "s2_rechain2_outputs_equal_clean_build"),
    "no_materialize": ("folder.go", "if r.GenCommit == r.Pending.Base {", "if true {", ["--only", "s2"], "s2_offline_view_equals_ls_tree"),
    "conflicts_not_listed": ("folder.go", 'r.Conflicts = jsonStrings(report["conflicts"])', "r.Conflicts = nil",
                             ["--only", "s2"], "s2_conflict_markers_and_listed"),
}

NOCAP = ("folder.go", '"git_refs=HEAD", "max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10),', '"git_refs=HEAD",')


def tree(dest, edits):
    subprocess.run(["rm", "-rf", dest], check=True)
    os.makedirs(dest)
    archive = subprocess.run(["git", "-C", HERE, "archive", "HEAD"], check=True, capture_output=True).stdout
    subprocess.run(["tar", "-x", "-C", dest], input=archive, check=True)
    for f, old, new in edits:
        path = os.path.join(dest, f)
        text = open(path).read()
        if text.count(old) != 1:
            raise SystemExit("folder_mutants: %r occurs %d times in %s" % (old, text.count(old), f))
        open(path, "w").write(text.replace(old, new))


def main():
    runner, names = sys.argv[1], sys.argv[2:] or list(MUTANTS)
    held = 0
    for name in names:
        f, old, new, args, target = MUTANTS[name]
        edits = [(f, old, new)]
        if args[-1] == "s2":
            edits.insert(0, NOCAP)
        src = os.path.join(WORK, name)
        tree(src, edits)
        env = dict(os.environ, FOLDER_SRC=src, FOLDER_TREE=os.path.join(WORK, name + "-bin"))
        p = subprocess.run([runner, "mutant-" + name] + args, env=env, capture_output=True, text=True)
        lines = [l for l in p.stdout.splitlines() if l.startswith(("PASS " + target + ":", "FAIL " + target + ":"))]
        ok = len(lines) == 1 and lines[0].startswith("FAIL")
        held += ok
        print("%s mutant=%s check=%s: %s" % ("HELD" if ok else "NOT-HELD", name, target, (lines or [p.stdout[-300:]])[0][:300]), flush=True)
    print("mutants total=%d held=%d" % (len(names), held))
    sys.exit(0 if held == len(names) else 1)


if __name__ == "__main__":
    main()
