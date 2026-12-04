#!/usr/bin/env python3
"""nmcensus.py [--crosscheck] <preset> <build-dir> <log-dir> <target>...

The link census, nm-based, replacing the -k 0 based linkstat* scripts.

DEFAULT (fast, seconds): no link is attempted.  For every target the objects of
its own link rule are FIRST built from the current sources -- `ninja -k 0` over
the objects only, never the link -- and then read with llvm-nm.  The build is
unconditional because no dry run can prove object freshness in this tree:
CMake's CONFIGURE_DEPENDS glob check is a FORCE edge, so `ninja -n` always lists
the re-configure first and hides the object plan behind it (measured: 824 of
jip_cdm's 1050 objects absent, dry run listing no compile step at all).  The
build is a no-op when nothing is out of date (measured 0.43 s over 1044 windows
objects), and the freshness mode of every target is printed from what that build
actually did (`fresh:` / `rebuilt:` / `BUILD FAILED`) and written into its
object log.  An object left over from an older commit used to be read for names
the current tree does not own (2026-12-04, w13-c-10: two UEAA names that the
delivery never exported; w15-nmcensus: 12 such names and one missing).  Then

  own_undefined = (union of U over the target's own objects)
                  minus (union of the symbols those objects define)

--crosscheck additionally runs `ninja -k 0 <target>` and requires the linker's
undefined set to be a SUBSET of own_undefined; a symbol no object of the target
references means foreign objects on the link line (a broken CMake graph) and is
printed as not_subset.

Objects that do not exist yet are built as OBJECTS only (`ninja <obj>`), never
by linking the target.  nm runs with 32 threads.

owner: main, 2026-12-04 11:33.  The first version (11:25) ran `ninja -k 0` for
every target and was therefore as slow as the scripts it replaces, and its
not_subset column was contaminated by that same pass.
"""
import os, re, subprocess, sys, collections, concurrent.futures

NM = "/usr/sbin/llvm-nm"
KNOWN = set()
FILT = "/usr/sbin/llvm-cxxfilt"


def own_objects(build_ninja, target):
    # ANY linker rule kind: 48 shared + 8 static + 26 executables exist, and the
    # 11:34 version matched only CXX_SHARED_LIBRARY, so geoview, geoviewbatch,
    # geoview_common and every test executable were skipped entirely.
    # Any linker rule spelling: CXX_SHARED_LIBRARY_LINKER__, EXECUTABLE_LINKER__,
    # CXX_EXECUTABLE_LINKER__ (geoview), CXX_STATIC_LIBRARY_LINKER__.  The
    # 11:40 version listed the kinds explicitly and, because re.match anchors
    # right after "build <out>: ", missed CXX_EXECUTABLE_LINKER__ -- so
    # geoview itself was still absent from the census.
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
        # (geoview.exe links 666 objects of geoview_units plus one CRT object).
        # Its debt IS those objects' debt, so measure them under this target.
        for tok in m.group(2).split():
            if tok.startswith("|") or not tok.endswith((".o", ".obj")):
                continue
            own = re.search(r"CMakeFiles/([A-Za-z0-9_]+)\.dir/", tok)
            if own and own.group(1) not in ("hrs_crt_stdio_options_objects",):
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
    hides every object it would rebuild (measured 2026-12-04, w13-c-10: 824 of
    jip_cdm's 1041 objects absent and the dry run showed only "[1/2] Re-running
    CMake...").  Callers must therefore never read "no [n/m] line" as "fresh"
    before the re-configure has been run.
    """
    return [l for l in out.splitlines()
            if re.match(r"^\[\d+/\d+\]", l) and not l.startswith("[0/")]


def main():
    args = sys.argv[1:]
    cross = "--crosscheck" in args
    args = [a for a in args if a != "--crosscheck"]
    preset, build, logdir = args[0], args[1], args[2]
    targets = args[3:]
    build_ninja = os.path.join(build, "build.ninja")
    tsv = open(os.path.join(logdir, "%s-nm.tsv" % preset), "w")
    tsv.write("preset\ttarget\tobjs\town_undefined\tlinker_undefined\tnot_subset\n")
    print("%-8s %-28s %6s %14s %15s %11s" %
          (preset, "target", "objs", "own_undefined", "linker_undefined", "not_subset"))
    total_u = total_o = 0
    # CONFIGURE FIRST (owner defect report 2026-12-04, w13-c-10).  A pending
    # CMake re-configure makes `ninja -n` print that ONE step and hide every
    # object it would rebuild -- measured: with 824 of jip_cdm's 1041 objects
    # absent from the tree, the dry run reported "[1/2] Re-running CMake..." and
    # nothing else, and a freshness rule that trusted it declared the tree fresh
    # and censused 217 objects instead of 1041.  The re-configure is therefore
    # run unconditionally before any object list is read: build.ninja is its
    # target and the command is a no-op when it is current.  The glob it runs
    # can change the object list, which is the second reason to do it first.
    with open(os.path.join(logdir, "%s-configure.log" % preset), "w") as cf:
        r = subprocess.run(["ninja", "-C", build, "build.ninja"],
                           capture_output=True, text=True)
        cf.write(r.stdout + r.stderr)
    print("         configure: %s" % ("ran CMake"
                                      if pending_work(r.stdout) else "up to date"))
    for t in targets:
        objs = own_objects(build_ninja, t)
        if not objs:
            continue
        paths = [o if o.startswith("/") else os.path.join(build, o) for o in objs]
        # FRESHNESS -- a present object is NOT a current object (owner defect
        # report 2026-12-04, w13-c-10).  This block used to build only the
        # MISSING objects and nm the rest as they lay, so an object left over
        # from an older commit was read for the symbol names of a tree that no
        # longer exists -- ?GetName and ?GetUnitSetDeprecated of
        # PropertyClassDeprecated were reported under their non-const `UEAA`
        # spellings long after af04d29bf corrected the header to `UEBA`, and
        # those `UEAA` names exist nowhere in the delivery.  Re-measured
        # 2026-12-04 15:04 (w15-nmcensus) as an A/B on ONE tree: the
        # stale-reading version of this file reported 12 names the current tree
        # does not own (?GetName x3 and ?GetUnitSetDeprecated under `UEAA`, the
        # four CollectionOfIndexableArtifact names, three can_delete_detail
        # names) and missed ?GetChildIDs@IndexableObject, which the current
        # sources do reference.
        #
        # EVERY object of the target's link rule is therefore built in every
        # run: `-k 0`, objects only, never a link.  Those objects are the ones
        # ninja itself compiles from the current sources and the current
        # command lines, so no staleness rule of ours can read past them.  This
        # is not the slow `ninja -k 0 <target>` of the 11:25 version (that one
        # LINKED); with nothing out of date it is a no-op -- measured over
        # jip_cdm's 1044 windows objects: 0.43 s, against 0.32 s for the dry run
        # alone.
        #
        # The `ninja -n` probe is kept and its verdict is printed, but it can
        # never decide freshness in this tree: CMake's CONFIGURE_DEPENDS glob
        # verification is a FORCE edge (`CMakeFiles/VerifyGlobs.cmake_force` ->
        # `CMakeFiles/cmake.verify_globs`), so every dry run lists "[1/2]
        # Re-running CMake..." and ninja stops the plan there, hiding the object
        # steps behind it.  MEASURED 2026-12-04 (w15-nmcensus): with 824 of
        # jip_cdm's 1050 objects absent, `ninja -n` over all of them printed the
        # re-configure step and no compile step at all; a probe trusting "no
        # object step" would have censused 226 objects and called that fresh.
        # Hence: probe for information, build always.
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
            # A number is still not published: with any object of the link rule
            # unbuilt, unreadable or unknown the union is over a partial set,
            # and the consumers of this census (~/scratch/openhrs/gapall.py,
            # qtportable.py) read <preset>-syms-<target>.txt with no way to see
            # how complete it is.  No file, no number -- the row says why in the
            # tsv instead of carrying a figure nobody can qualify.
            print("%-8s %-28s %6d %14s %15s %11s" %
                  (preset, t, 0, "-", "-", "-"))
            tsv.write("%s\t%s\t%d\t%s\t%s\t%s\n" % (preset, t, 0, "-", "-", "-"))
            continue
        paths = [p for p in paths if os.path.exists(p)]
        if not paths:
            continue
        U, D = set(), set()
        with concurrent.futures.ThreadPoolExecutor(max_workers=32) as ex:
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
                cmp_own = demangle(own) if preset == "linux" else own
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
