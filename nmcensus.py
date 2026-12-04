#!/usr/bin/env python3
"""nmcensus.py [options] <preset> <build-dir> <log-dir> [<target>...]

Link census of a CMake/Ninja build tree, read from the objects with llvm-nm.
For every linked target (all of them when none is named) it reports

  own_undefined = (union of U over the target's own objects)
                  minus (union of the symbols those objects define)

which is that target's own unresolved debt, independent of whether its
dependencies build and of what its link line happens to carry.

Before reading anything it runs the CMake re-configure (`ninja build.ninja`),
and before reading a target it builds every object of that target's link rule
with `ninja -k 0` -- objects only, never the link. A present object is not a
current object, and no dry run can prove freshness: CMake's CONFIGURE_DEPENDS
glob check is a FORCE edge, so `ninja -n` lists the re-configure and hides the
object steps behind it. With nothing out of date the build is a no-op. A
target whose objects could not all be built, are missing or are unknown to
ninja gets no number at all: a union over a partial set is not a statement
about the current tree.

Options:
  --crosscheck        also run `ninja -k 0 <target>` (a real link) and require
                      the linker's undefined names to be a subset of
                      own_undefined, compared both as mangled and demangled
                      names; the rest is printed as not_subset (objects on the
                      link line that the target does not own)
  --ignore-object-library NAME
                      for a target with no objects of its own (it links
                      another target's objects), skip objects of CMake target
                      NAME, e.g. a runtime-startup object library (repeatable)
  --nm PATH, --cxxfilt PATH
                      tools to use (default: llvm-nm and llvm-cxxfilt on PATH)
  --jobs N            parallel nm processes (default: CPU count)

Writes <log-dir>/<preset>-nm.tsv, <preset>-syms-<target>.txt (the own
undefined names, one per line), <preset>-objects-<target>.log (the object
build), <preset>-configure.log and, with --crosscheck, <preset>-<target>.log.
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys

NM = FILT = None
KNOWN = set()
# CMake's Ninja generator names every link rule <KIND>_LINKER__<target>_<config>.
LINK_RULE = re.compile(r"^build [^:]+: \S*LINKER__([A-Za-z0-9_]+?)_(Release|Debug|RelWithDebInfo|MinSizeRel)\s")


def linked_targets(build_ninja):
    """Every target that has a link rule (shared, static, executable)."""
    names = set()
    for line in open(build_ninja, errors="replace"):
        m = LINK_RULE.match(line)
        if m:
            names.add(m.group(1))
    return sorted(names)


def own_objects(build_ninja, target, ignored=()):
    # Any linker rule spelling: CXX_SHARED_LIBRARY_LINKER__, EXECUTABLE_LINKER__,
    # CXX_EXECUTABLE_LINKER__, CXX_STATIC_LIBRARY_LINKER__. Listing the kinds
    # explicitly once missed CXX_EXECUTABLE_LINKER__ and dropped executables.
    pat = re.compile(r"^build ([^:]+): \S*LINKER__%s_[A-Za-z]+ (.*)$" % re.escape(target))
    for line in open(build_ninja, errors="replace"):
        m = pat.match(line)
        if not m:
            continue
        objs = []
        for tok in m.group(2).split():
            if tok.startswith("|") or not tok.endswith((".o", ".obj")):
                continue
            own = re.search(r"CMakeFiles/([A-Za-z0-9_]+)\.dir/", tok)
            if own and own.group(1) == target:
                objs.append(tok)
        if objs:
            return objs
        # No objects of its own: this target links another target's objects
        # (an executable over an object library). Its debt IS those objects'
        # debt, so measure them under this target.
        for tok in m.group(2).split():
            if tok.startswith("|") or not tok.endswith((".o", ".obj")):
                continue
            own = re.search(r"CMakeFiles/([A-Za-z0-9_]+)\.dir/", tok)
            if own and own.group(1) not in ignored:
                objs.append(tok)
        return objs
    return []


def nm_one(path):
    r = subprocess.run([NM, path], capture_output=True, text=True)
    u, d = set(), set()
    for line in r.stdout.splitlines():
        f = line.split()
        if len(f) < 2:
            continue
        kind, name = f[-2], f[-1]
        if kind in ("U", "w"):
            u.add(name)
        elif kind in ("T", "D", "B", "R", "V", "C", "W", "i", "s"):
            d.add(name)
    return u, d


def linker_undefined(log):
    try:
        t = open(log, errors="replace").read()
    except FileNotFoundError:
        return None
    s = set(re.findall(r"undefined symbol: (\S+)", t))
    s |= set(re.findall(r"undefined reference to `([^']+)'", t))
    return s


def demangle(names):
    if not names:
        return set()
    out = subprocess.run([FILT], input="\n".join(sorted(names)) + "\n",
                         capture_output=True, text=True).stdout
    return set(out.splitlines())


def pending_work(out):
    """The [n/m] step lines of a ninja listing, minus its [0/..] bookkeeping.

    `ninja -n` with a CMake re-configure pending prints THAT step alone and
    hides every object it would rebuild, so callers must never read "no [n/m]
    line" as "fresh" before the re-configure has been run.
    """
    return [l for l in out.splitlines()
            if re.match(r"^\[\d+/\d+\]", l) and not l.startswith("[0/")]


def tool(path, name):
    found = path or shutil.which(name)
    if not found or not os.access(found, os.X_OK):
        sys.exit("nmcensus: %s not found (pass --%s PATH)" % (path or name, name.split("-")[-1]))
    return found


def main():
    global NM, FILT
    ap = argparse.ArgumentParser(description="Link census of a CMake/Ninja build tree; see the module docstring.")
    ap.add_argument("--crosscheck", action="store_true")
    ap.add_argument("--ignore-object-library", action="append", default=[])
    ap.add_argument("--nm")
    ap.add_argument("--cxxfilt")
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("preset")
    ap.add_argument("build")
    ap.add_argument("logdir")
    ap.add_argument("targets", nargs="*")
    a = ap.parse_args()
    NM = tool(a.nm, "llvm-nm")
    FILT = tool(a.cxxfilt, "llvm-cxxfilt") if a.crosscheck else None
    cross, preset, build, logdir = a.crosscheck, a.preset, a.build, a.logdir
    build_ninja = os.path.join(build, "build.ninja")
    if not os.path.isfile(build_ninja):
        sys.exit("nmcensus: %s does not exist; <build-dir> must be a configured CMake/Ninja tree" % build_ninja)
    os.makedirs(logdir, exist_ok=True)
    tsv = open(os.path.join(logdir, "%s-nm.tsv" % preset), "w")
    tsv.write("preset\ttarget\tobjs\town_undefined\tlinker_undefined\tnot_subset\n")
    print("%-8s %-28s %6s %14s %15s %11s" %
          (preset, "target", "objs", "own_undefined", "linker_undefined", "not_subset"))
    total_u = total_o = 0
    # CONFIGURE FIRST. A pending CMake re-configure makes `ninja -n` print that
    # one step and hide every object it would rebuild, and the glob it runs can
    # change the object lists. build.ninja is its target; a no-op when current.
    with open(os.path.join(logdir, "%s-configure.log" % preset), "w") as cf:
        r = subprocess.run(["ninja", "-C", build, "build.ninja"],
                           capture_output=True, text=True)
        cf.write(r.stdout + r.stderr)
    if r.returncode != 0:
        sys.exit("nmcensus: re-configure (`ninja -C %s build.ninja`) failed with exit %d; see %s"
                 % (build, r.returncode, os.path.join(logdir, "%s-configure.log" % preset)))
    print("         configure: %s" % ("ran CMake" if pending_work(r.stdout) else "up to date"))
    targets = a.targets or linked_targets(build_ninja)
    for t in targets:
        objs = own_objects(build_ninja, t, a.ignore_object_library)
        if not objs:
            continue
        paths = [o if o.startswith("/") else os.path.join(build, o) for o in objs]
        # FRESHNESS: every object of the link rule is built (`-k 0`, objects
        # only, never the link), so no object left over from an older commit
        # is read. The dry run is recorded for information only: the CMake
        # glob check is a FORCE edge that hides the object steps from it.
        if not KNOWN:
            out = subprocess.run(["ninja", "-C", build, "-t", "targets", "all"],
                                 capture_output=True, text=True).stdout
            KNOWN.update(l.split(":")[0] for l in out.splitlines() if ":" in l)
        rel = [os.path.relpath(p, build) for p in paths]
        ok = [r for r in rel if r in KNOWN]
        unknown = [r for r in rel if r not in KNOWN]
        if unknown:
            print("         unknown-to-ninja objects: %d (e.g. %s)"
                  % (len(unknown), unknown[0][:80]))
        logpath = os.path.join(logdir, "%s-objects-%s.log"
                               % (preset, t.replace("/", "_")))
        built = 0          # object compile steps ninja actually ran
        failure = ""       # the first non-zero exit of a real build chunk
        with open(logpath, "w") as lf:
            dry = subprocess.run(["ninja", "-C", build, "-n"] + ok,
                                 capture_output=True, text=True)
            work = pending_work(dry.stdout)
            object_work = [x for x in work if "Re-running CMake" not in x]
            lf.write("dry run: %d step(s), %d of them not the CMake re-configure\n"
                     % (len(work), len(object_work)))
            lf.write(dry.stdout + dry.stderr)
            for i in range(0, len(ok), 200):
                r = subprocess.run(["ninja", "-C", build, "-k", "0"] + ok[i:i + 200],
                                   capture_output=True, text=True)
                lf.write(r.stdout + r.stderr)
                built += len(re.findall(r"^\[\d+/\d+\] Building .* object ",
                                        r.stdout, re.M))
                # The exit code is NOT optional: `-k 0` keeps going after a
                # failed compile and leaves the previous object in place, so a
                # silent failure here is a stale read -- the very defect this
                # block exists to prevent.
                if r.returncode != 0 and not failure:
                    # ONE line, whatever the compiler's diagnostics look like:
                    # the mode string is a log line, not a log dump (measured
                    # 2026-12-04 with a real clang error: the whole caret block
                    # landed inside it).
                    lines = (r.stderr + "\n" + r.stdout).splitlines()
                    pick = next((l for l in lines if " error: " in l), "")
                    if not pick:
                        pick = next((l for l in reversed(lines) if l.strip()), "")
                    failure = "exit=%d (%s)" % (
                        r.returncode, pick.replace("\r", "").strip()[:120])
            if built:
                mode = "rebuilt: %d of %d objects were out of date and built" % (
                    built, len(ok))
            else:
                mode = ("fresh: 0 of %d objects out of date (the build is the "
                        "proof; the dry run cannot decide it: %d step(s), %d not "
                        "the CMake re-configure)" % (len(ok), len(work), len(object_work)))
            if failure:
                mode = ("BUILD FAILED %s -- objects it could not rebuild are "
                        "read as they lie; %s" % (failure, mode))
            lf.write(mode + "\n")
        missing = [p for p in paths if not os.path.exists(p)]
        if missing:
            mode += ("; MISSING ON DISK: %d of %d listed objects (e.g. %s)"
                     % (len(missing), len(paths), missing[0][:80]))
        if unknown:
            # An object ninja does not know cannot be built or checked, so it is
            # read as it lies: same stale-read class as a failed build.
            mode += ("; UNKNOWN TO NINJA: %d object(s) read as they lie (e.g. %s)"
                     % (len(unknown), unknown[0][:80]))
        print("         %s: %s" % (t, mode))
        if ("BUILD FAILED" in mode or "MISSING ON DISK" in mode
                or "UNKNOWN TO NINJA" in mode):
            print("         WARNING %s: the nm pass for this target is SKIPPED "
                  "-- it would not be a statement about the current tree -- %s"
                  % (t, mode))
            # No number is published: with any object of the link rule unbuilt,
            # unreadable or unknown the union is over a partial set, and readers
            # of <preset>-syms-<target>.txt cannot see how complete it is. A
            # file left by an earlier run is removed for the same reason.
            stale = os.path.join(logdir, "%s-syms-%s.txt" % (preset, t.replace("/", "_")))
            if os.path.exists(stale):
                os.remove(stale)
            print("%-8s %-28s %6d %14s %15s %11s" %
                  (preset, t, 0, "-", "-", "-"))
            tsv.write("%s\t%s\t%d\t%s\t%s\t%s\n" % (preset, t, 0, "-", "-", "-"))
            continue
        paths = [p for p in paths if os.path.exists(p)]
        if not paths:
            continue
        U, D = set(), set()
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
            for u, d in ex.map(nm_one, paths):
                U |= u
                D |= d
        own = U - D
        total_u += len(own)
        with open(os.path.join(logdir, "%s-syms-%s.txt"
                               % (preset, t.replace("/", "_"))), "w") as sf:
            sf.write("\n".join(sorted(own)) + "\n")
        total_o += len(paths)
        link = notsub = None
        if cross:
            log = os.path.join(logdir, "%s-%s.log" % (preset, t.replace("/", "_")))
            subprocess.run(["ninja", "-C", build, "-k", "0", t],
                           stdout=open(log, "w"), stderr=subprocess.STDOUT)
            link = linker_undefined(log)
            if link is not None:
                # Linkers report names mangled (lld-link) or demangled (GNU ld,
                # ld.lld): compare against both spellings.
                cmp_own = own | demangle(own)
                notsub = len(link - cmp_own)
                if notsub:
                    print("         not-a-subset samples: %s" %
                          "; ".join(x[:80] for x in sorted(link - cmp_own)[:4]))
        print("%-8s %-28s %6d %14d %15s %11s" %
              (preset, t, len(paths), len(own),
               "-" if link is None else len(link),
               "-" if notsub is None else notsub))
        tsv.write("%s\t%s\t%d\t%d\t%s\t%s\n" %
                  (preset, t, len(paths), len(own),
                   "-" if link is None else len(link),
                   "-" if notsub is None else notsub))
    print("%-8s %-28s %6d %14d" % (preset, "TOTAL", total_o, total_u))
    tsv.close()


if __name__ == "__main__":
    main()
