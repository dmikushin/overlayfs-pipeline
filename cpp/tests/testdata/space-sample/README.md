# space-sample fixtures

Inputs for the sampler port (cpp/core/space_sample.{hpp,cpp}, Go's
internal/engine/spaceloop.go "sampling"). The expected values in
cpp/tests/space_sample_test.cpp are Go's, recorded on 2026-12-14 on this host
by a temporary probe test in package engine that ran Go's own parsing over
these files: cgroupMemory and fuseMounts on the paths below, and meminfo's and
psiSomeAvg10's loops copied verbatim over the fixture text because those two
open /proc through a literal. go-probe.out is that run's output, verbatim (.out, not .log: cpp/.gitignore
ignores *.log). go-numbers.out is the same for strconv's decisions on
tokens the parsers see (go-numbers-probe.go.txt is that probe). The
probe was deleted after recording; nothing here was taken from the C++ port.

readings/meminfo, readings/meminfo-partial
    /proc/meminfo stands-in: full, and one without MemAvailable.
readings/pressure/{memory,cpu}
    /proc/pressure/<resource> stands-in.
readings/cgroup-full
    memory.max (limit) and memory.current.
readings/cgroup-max
    memory.max "max" (no limit) with memory.current.
readings/cgroup-partial
    memory.max alone (memory.current missing).
readings/cgroup-none
    only .keep: neither file (git cannot carry an empty directory).
fuse.conf, fuse-default, fuse-comment, fuse-bad, fuse-zero, fuse-key-padded,
fuse-equals-later
    fuse.conf and /proc/self/mountinfo stands-ins (two FUSE mounts in every
    mountinfo but fuse.conf's, which carries all of this host's plus two
    synthetic ones).
fuse-no-mountinfo
    a fuse.conf with no mountinfo beside it.

## W9C review probes (2026-12-16)

Recorded the same way as go-numbers.out: a temporary probe test in package
engine on this host, its output copied verbatim, the probe kept as .go.txt.

go-w9c.out / go-w9c-probe.go.txt
    strconv.ParseFloat and strconv.Atoi on the review's tokens, unix.Statfs's
    error text for a missing path, os.ReadDir against readdir, and sampleSpace's
    Free on a /dev/shm store with user_quota=auto.
go-w9c-underscore.out / go-w9c-underscore-probe.go.txt
    Where ParseFloat allows '_' (a hexadecimal mantissa may begin with one;
    an exponent may not).
go-w9c-err.out / go-w9c-err-probe.go.txt
    statfs's error text for a missing path, a file-as-directory, a symlink
    loop; psiSomeAvg10 with an empty cgroup.
go-w9c-fd.out / go-w9c-fd-probe.go.txt
    len(os.ReadDir("/proc/self/fd")) next to a raw readdir of the same
    directory.
