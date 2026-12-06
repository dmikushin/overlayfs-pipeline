# Optional tool: link census

Installed only with `install.sh --tool nmcensus`; not part of the engine.

## Link census (`nmcensus.sh`, `nmcensus.py`)

`nmcensus.py [--crosscheck] [--ignore-object-library NAME]... [--nm P] [--cxxfilt P] [--jobs N] PRESET BUILD_DIR LOG_DIR [TARGET...]` works on any configured CMake/Ninja tree. For every target with a link rule (`<KIND>_LINKER__<target>_<config>`, C and C++, shared, static, executable; all of them when none is named) it runs the re-configure, builds the target's objects with `ninja -k 0` (never the link), and reports own_undefined = U minus own definitions over those objects. A target with no objects of its own is measured over the objects it links, minus `--ignore-object-library` targets. A target whose objects did not all build, are missing or are unknown to ninja gets no number and its old symbol file is removed. `--crosscheck` links each target and counts linker undefined names (matched mangled or demangled) that are not in own_undefined.

`nmcensus.sh [options] OUTDIR PRESET...` runs it for `build/<PRESET>` at the tip of the published ref through `"$OVERLAY_LAND" --exec -o OUTDIR`, where `OVERLAY_LAND` is the project's landing entry point (it must accept `--exec -o DIR -- CMD`); results come back as a tar stream, so the pipeline never writes the caller's directory. It has no settings of its own.
