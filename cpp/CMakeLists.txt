# Build for the C++ port of the Workspace service (R9).
#
# Two configurations, one source tree:
#   release    WS_TESTHOOKS=OFF (the default): hooks_release.cpp, whose kill
#              hook has no branch and no variable name; a test reads a binary
#              linked against this library and fails if the
#              BUILD_SNAPSHOTTER_TEST_* names exist in it.
#   testhooks  WS_TESTHOOKS=ON: cpp/core/hooks_testhooks.cpp, a sample program
#              printing the hook variable, and the tests that fork children and
#              let the real hook kill them.
#
# In either configuration the build produces:
#   wscore            static library: the crash-safety core (cpp/core/*.cpp) plus
#                     the fuse-overlayfs fork sources it reuses (ovl::sys,
#                     ovl::log, ovl::FsError), compiled from FORK_DIR into THIS
#                     target (R9: the fork is neither edited nor built through its
#                     own CMakeLists). 12 modules: see WS_FORK_SOURCES.
#   wscore_samples    a program linked against wscore that prints the hook
#                     variable; the strings test reads it
#   wscore_tests      GoogleTest binary linked against wscore
#
# WS_BUILD_FORK_SOURCES=ON (off by default) compiles the fork's WHOLE src/, its
# overlay and its fuse stack, into wscore: the control that showed the link
# group below is unnecessary (rebuild with this option to reproduce). The core needs only the
# modules in WS_FORK_SOURCES.
#
# R9: FORK_DIR defaults to ../third_party/fuse-overlayfs (relative to this
# directory) and must point at an initialised checkout of the fork. A linked
# worktree of the main repository does not fill its submodule, so a build inside
# one passes the main checkout's path:
#   -DFORK_DIR=<main checkout>/third_party/fuse-overlayfs
#
# The build directory selects the configuration: configure a fresh directory
# with -DWS_TESTHOOKS=ON for the testhooks build and never reconfigure a
# directory from one configuration into the other.
#
# Build and test with cpp/run-tests.sh, not by assembling the lines above by
# hand: it resolves the checkout from its own path, checks that the fork binary
# named below exists BEFORE building (three reviewers configured without
# OVERLAYFS_PIPELINE_SCRATCH, so WS_FUSE_BIN named a missing binary and the FUSE
# tests failed while the tree was sound), configures a directory per
# configuration under scratch/overlayfs-pipeline/cpp-build, and never writes in
# this tree.
#   cpp/run-tests.sh [--build-root DIR] [--config release|testhooks|both] [-j N] [ctest args...]

cmake_minimum_required(VERSION 3.25)

project(wscore VERSION 0.1.0 DESCRIPTION "Workspace service in C++, crash-safety core" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23 CACHE STRING "C++ standard")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(WS_TESTHOOKS "Build with kill hooks (BUILD_SNAPSHOTTER_TEST_*); never ship this" OFF)
option(WS_BUILD_FORK_SOURCES "Compile the fork's whole src/ into wscore, the link-order control" OFF)
option(WS_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(WS_TESTHOOKS AND CMAKE_BUILD_TYPE STREQUAL "Release")
    message(FATAL_ERROR "wscore: WS_TESTHOOKS=ON with CMAKE_BUILD_TYPE=Release; "
            "the testhooks build is Debug and a release build carries no hook")
endif()

set(FORK_DIR "../third_party/fuse-overlayfs" CACHE PATH
    "Path to an initialised checkout of the fuse-overlayfs fork")
get_filename_component(FORK_DIR "${FORK_DIR}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set_property(CACHE FORK_DIR PROPERTY VALUE "${FORK_DIR}")
if(NOT EXISTS "${FORK_DIR}/src/sys/stdfs.cpp")
    message(FATAL_ERROR "wscore: FORK_DIR=${FORK_DIR} has no src/sys/stdfs.cpp. In a linked "
            "worktree the fork submodule is empty: pass -DFORK_DIR=<main checkout>/third_party/fuse-overlayfs")
endif()
message(STATUS "wscore: fork sources from ${FORK_DIR}")

find_program(WS_CCACHE ccache)
if(WS_CCACHE)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${WS_CCACHE}")
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(YAML yaml-0.1 REQUIRED)
if(NOT YAML_FOUND)
    message(FATAL_ERROR "wscore: libyaml (pkg-config yaml-0.1) is required for project-file parsing (ruling R14)")
endif()

add_compile_options(-Wall -Wextra -Werror)
if(WS_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# wscore
# ---------------------------------------------------------------------------

# The fork modules compiled here so that libc is reached only through ovl::sys
# (the fork's own boundary rule, stdfs.hpp) or, for the calls ovl::sys does not
# wrap (getpid, clock_gettime, localtime_r, getenv), through our core/sysx:
#   error.cpp  the ovl::FsError definitions (sys/io.cpp and stdfs.cpp return
#              FsError, which is ovl::FsError{errno})
#   util.cpp   io_error_display, which FsError::to_string uses
#   log.cpp    ovl::log, which sys/process.cpp uses
#   dir.cpp    the DIR* owner, which sys/stdfs.cpp uses
# The fuse-device, mount and openat2 modules are not part of the core.
set(WS_FORK_SOURCES
    "${FORK_DIR}/src/sys/mod.cpp"
    "${FORK_DIR}/src/sys/io.cpp"
    "${FORK_DIR}/src/sys/stdfs.cpp"
    "${FORK_DIR}/src/sys/dir.cpp"
    "${FORK_DIR}/src/sys/fs.cpp"
    "${FORK_DIR}/src/sys/xattr.cpp"
    "${FORK_DIR}/src/sys/statx.cpp"
    "${FORK_DIR}/src/sys/process.cpp"
    "${FORK_DIR}/src/log.cpp"
    "${FORK_DIR}/src/error.cpp"
    "${FORK_DIR}/src/util.cpp")

if(WS_TESTHOOKS)
    set(WS_HOOKS_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/hooks_testhooks.cpp")
    set(WS_CHILD_ENV_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/child_env_testhooks.cpp")
    set(WS_JOURNAL_ENV_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/journal_points_env_testhooks.cpp")
else()
    set(WS_HOOKS_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/hooks_release.cpp")
    set(WS_CHILD_ENV_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/child_env_release.cpp")
    set(WS_JOURNAL_ENV_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/core/journal_points_env_release.cpp")
endif()

add_library(wscore STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/atomic_write.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/audit.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/sysx.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/lock.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/path_util.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/publication.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/child_env.cpp"
    "${WS_CHILD_ENV_SOURCE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/io_error.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/json_go.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/journal.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/journal_folder.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/journal_points.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/overlay_base.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/overlay_seed.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/store_loss.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/project_claim.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_restore_state.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_restore_plan.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_restore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/git_source.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/modules.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/project.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/project_yaml.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/space_ledger.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/space_sample.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/quota.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/gc_plan.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/gc_sweep.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/snapstore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/runtime_state.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/workspace_record.cpp"
    "${WS_JOURNAL_ENV_SOURCE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_fuse.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_repo.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_overlay.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_rechain.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_shadow.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_lifecycle.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/reaper.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/overlay_folder.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/folder_tick.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/identity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/control_protocol.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/control_server.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/commands.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/control_client.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/handover.cpp"
    "${WS_HOOKS_SOURCE}"
    ${WS_FORK_SOURCES})
target_include_directories(wscore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" PUBLIC "${FORK_DIR}/src" PRIVATE ${YAML_INCLUDE_DIRS})
target_link_libraries(wscore PUBLIC Threads::Threads ${YAML_LIBRARIES})
target_compile_features(wscore PUBLIC cxx_std_23)
if(WS_TESTHOOKS)
    target_compile_definitions(wscore PUBLIC WS_TESTHOOKS=1)
endif()

add_executable(wscore_control "${CMAKE_CURRENT_SOURCE_DIR}/control_main.cpp")
target_link_libraries(wscore_control PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

add_executable(wscore_handover "${CMAKE_CURRENT_SOURCE_DIR}/handover_main.cpp")
target_link_libraries(wscore_handover PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

add_executable(wscore_client "${CMAKE_CURRENT_SOURCE_DIR}/client_main.cpp")
target_link_libraries(wscore_client PRIVATE "$<LINK_GROUP:RESCAN,wscore>")
add_executable(wscore_snap_helper "${CMAKE_CURRENT_SOURCE_DIR}/snapstore_helper.cpp")
target_link_libraries(wscore_snap_helper PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

add_executable(wscore_samples "${CMAKE_CURRENT_SOURCE_DIR}/core/samples_main.cpp")
# The same link group the fork's own daemon uses for its two static libraries
# (CMakeLists.txt of the fork, fuse-overlayfs target): libc holds weak
# references to wscore's libc++-only section symbols (fchmod, mkstemp, flock,
# mkdtemp) and the linker resolves them BEFORE the archive is searched, after
# which nothing pulls atomic_write.cpp's section in. RESCAN searches wscore
# again until an iteration adds nothing.
target_link_libraries(wscore_samples PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

# The rechain kill-point child. A fresh exec, so the kill hook reads this
# process's environment and not a value the test process already cached.
add_executable(wscore_rechain_child "${CMAKE_CURRENT_SOURCE_DIR}/rechain_child_main.cpp")
target_link_libraries(wscore_rechain_child PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

# Fresh exec for the create/remove kill points. The hook reads this process's
# environment, not a value the test process already cached.
add_executable(wscore_lifecycle_child "${CMAKE_CURRENT_SOURCE_DIR}/lifecycle_child_main.cpp")
target_link_libraries(wscore_lifecycle_child PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

# Fresh exec for the restore's kill points (folder-planned, folder-applying,
# folder-written, folder-applied): the same reason as the rechain child.
add_executable(wscore_restore_child "${CMAKE_CURRENT_SOURCE_DIR}/core/restore_child_main.cpp")
target_link_libraries(wscore_restore_child PRIVATE "$<LINK_GROUP:RESCAN,wscore>")

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

# Tests build unless the caller passes -DBUILD_TESTING=OFF. include(CTest)
# defines that option default ON. A bare enable_testing() left BUILD_TESTING
# unset, the guard below treated unset as off, and ctest then exited 0 with
# "No tests were found".
include(CTest)
if(NOT BUILD_TESTING)
    message(STATUS "wscore: BUILD_TESTING=OFF, test targets skipped")
    return()
endif()

# GoogleTest: the fork's own submodule when initialised (the fork's
# CMakeLists.txt uses the same path and target names), otherwise the system
# package (pacman gtest).
if(EXISTS "${FORK_DIR}/third_party/googletest/CMakeLists.txt")
    add_subdirectory("${FORK_DIR}/third_party/googletest" "${CMAKE_BINARY_DIR}/googletest" EXCLUDE_FROM_ALL)
    message(STATUS "wscore: GoogleTest from ${FORK_DIR}/third_party/googletest")
else()
    find_package(GTest REQUIRED)
    message(STATUS "wscore: GoogleTest from the system (no submodule at ${FORK_DIR}/third_party/googletest)")
endif()
include(GoogleTest)

# tests/<name>.cpp, every case run against wscore. In the testhooks
# configuration this is the binary that may fork children and let the real hook
# kill them; the release configuration runs the same cases, which pass because
# the hook is a no-op there (the cases that assert a kill are guarded by
# WS_TESTHOOKS).
# support.cpp holds the fixtures (TempDir, Child, strings_of) and has no TEST().
file(GLOB WS_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
list(SORT WS_TEST_SOURCES)

add_executable(wscore_tests ${WS_TEST_SOURCES})
# LINK_GROUP RESCAN: see the samples target. The build pauses after finding
# libc's weak section-symbol references, so a plain `wscore libwscore.a` link
# order decides for or against archive members (control: WS_BUILD_FORK_SOURCES); the group
# makes the member set independent of search order.
target_link_libraries(wscore_tests PRIVATE "$<LINK_GROUP:RESCAN,wscore>" GTest::gtest GTest::gtest_main)
# The samples program built FROM THIS LIBRARY: the strings test reads exactly
# the binary the release configuration (or the testhooks one) produces.
# The fork binary the folder FUSE tests mount with: the pinned build, named as
# tests/scratch_paths.py fork_binary names it (scratch root
# $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch; fuse-build/fuse-overlayfs-
# <12 hex of the submodule commit>). -DWS_FUSE_BIN overrides; no other fallback.
if(NOT WS_FUSE_BIN)
    if(DEFINED ENV{OVERLAYFS_PIPELINE_SCRATCH} AND NOT "$ENV{OVERLAYFS_PIPELINE_SCRATCH}" STREQUAL "")
        set(_ws_scratch "$ENV{OVERLAYFS_PIPELINE_SCRATCH}")
    else()
        set(_ws_scratch "${CMAKE_CURRENT_SOURCE_DIR}/../.scratch")
    endif()
    execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}/.." ls-tree HEAD third_party/fuse-overlayfs
        OUTPUT_VARIABLE _ws_pin_line OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _ws_pin_rc)
    # CMake regex has no {n} quantifier: match the commit field, then check its length.
    string(REGEX MATCH "commit [0-9a-f]+" _ws_pin "${_ws_pin_line}")
    string(REPLACE "commit " "" _ws_pin "${_ws_pin}")
    string(LENGTH "${_ws_pin}" _ws_pin_len)
    if(NOT _ws_pin_rc EQUAL 0 OR _ws_pin_len LESS 12)
        message(FATAL_ERROR "wscore: git ls-tree HEAD third_party/fuse-overlayfs printed no commit; pass -DWS_FUSE_BIN")
    endif()
    string(SUBSTRING "${_ws_pin}" 0 12 _ws_pin12)
    set(WS_FUSE_BIN "${_ws_scratch}/fuse-build/fuse-overlayfs-${_ws_pin12}")
endif()
# Every test temp dir lives under $TMPDIR, and nothing may go to /tmp (the
# owner's rule: /tmp is RAM-backed tmpfs, swept hourly). ws::test::TempDir
# reads it and refuses to make a dir without it (tests/support.hpp).
#
# <scratch>/t/<config>-<8 hex of the build root>, never under the build
# directory: a test binds a control socket under its temp dir and
# sockaddr_un.sun_path holds 107 bytes, which a build root as short as
# swarm/tmpx/build already broke at 107 for testhooks (2026-12-14). The scratch
# root is the one WS_FUSE_BIN is resolved against, and cpp/run-tests.sh computes
# this same value, creates the directory and removes it after the run.
if(DEFINED ENV{OVERLAYFS_PIPELINE_SCRATCH} AND NOT "$ENV{OVERLAYFS_PIPELINE_SCRATCH}" STREQUAL "")
    set(_ws_tmp_scratch "$ENV{OVERLAYFS_PIPELINE_SCRATCH}")
    set(WS_TEST_TMPDIR_BASE "$ENV{OVERLAYFS_PIPELINE_SCRATCH}" CACHE INTERNAL "scratch root of the test TMPDIR, kept across configures")
else()
    # The value the first configure took: a later configure without the
    # variable keeps the same test TMPDIR (the one the ctest tests name, and the
    # one run-tests.sh computes), instead of .scratch under the checkout the
    # binary is built from.
    if(WS_TEST_TMPDIR_BASE)
        set(_ws_tmp_scratch "${WS_TEST_TMPDIR_BASE}")
    else()
        set(_ws_tmp_scratch "${CMAKE_CURRENT_SOURCE_DIR}/../.scratch")
    endif()
endif()
# The absolute parent path with its leading slash: run-tests.sh hashes exactly
# this string. A split/join on "/" dropped the leading slash and the two hashes
# disagreed (TMPX review, 2026-12-14).
get_filename_component(_ws_build_config "${CMAKE_BINARY_DIR}" NAME)
get_filename_component(_ws_build_root "${CMAKE_BINARY_DIR}" DIRECTORY)
string(SHA1 _ws_build_hex "${_ws_build_root}")
string(SUBSTRING "${_ws_build_hex}" 0 8 _ws_build_hex)
set(WS_TEST_TMPDIR "${_ws_tmp_scratch}/t/${_ws_build_config}-${_ws_build_hex}")
message(STATUS "wscore: test TMPDIR ${WS_TEST_TMPDIR}")
# The directory must exist when the tests run: ctest's own tests
# (CTest.NoTmpdirFailsWhenAsked) need it too and a test cannot be the creator
# without depending on the order. cpp/run-tests.sh CREATES it fresh before
# every run (its reset_test_tmpdir), so it is not made here: a directory made
# at configure time is emptied by nothing, and every test run this scratch root
# ever served kept its results in one that no run owned.
target_compile_definitions(wscore_tests PRIVATE
    "WS_FUSE_BIN=\"${WS_FUSE_BIN}\""
    "WS_FOLDER_FUSE_WORK=\"${WS_TEST_TMPDIR}/folder-fuse-work\""
    "WS_SAMPLES=\"$<TARGET_FILE:wscore_samples>\""
    "WS_SELF=\"$<TARGET_FILE:wscore_tests>\""
    "WS_SNAP_HELPER=\"$<TARGET_FILE:wscore_snap_helper>\""
    "WS_CONTROL=\"$<TARGET_FILE:wscore_control>\""
    "WS_HANDOVER=\"$<TARGET_FILE:wscore_handover>\""
    "WS_CLIENT=\"$<TARGET_FILE:wscore_client>\""
    "WS_REPO=\"${CMAKE_CURRENT_SOURCE_DIR}/..\""
    "WS_RECHAIN_CHILD=\"$<TARGET_FILE:wscore_rechain_child>\""
    "WS_LIFECYCLE_CHILD=\"$<TARGET_FILE:wscore_lifecycle_child>\""
    "WS_RESTORE_CHILD=\"$<TARGET_FILE:wscore_restore_child>\""
    "WS_PROTOCOL=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/protocol\""
    "WS_CORPUS_GO=\"${CMAKE_CURRENT_SOURCE_DIR}/../internal/engine/protocol_corpus_test.go\""
    "WS_FORMATS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/formats\""
    "WS_ENGINE_TESTDATA=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/engine/testdata\""
    "WS_CPP_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\""
    "WS_GOLDENS=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/goldens\""
    "WS_FORMATS=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/formats\""
    "WS_CPP_GOLDENS=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/goldens\""
    "WS_OVERLAY_GOLDENS=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/engine/testdata/overlay\""
    "WS_TEST_DIR=\"${WS_TEST_TMPDIR}/audit-work\""
    # ws::test::TestStarted appends every PID a test records here, so that a
    # process a killed test binary could not stop is not lost: the launched
    # form of every test (below) empties it before the test runs, and
    # Handover.NoProcessLeftFromAnEarlierRun fails on what it found and stops
    # it. cpp/run-tests.sh removes the directory with it.
    "WS_STARTED_RECORD=\"${WS_TEST_TMPDIR}/handover-started.pids\"")
# The release stamp tests assert against (identity_test.cpp): the commit of
# this source tree, as a release build names it. -DWS_RELEASE_COMMIT overrides.
# A tree with no commit is refused, not stamped "unknown": the test would then
# pass on a value neither the build nor the goldens can vouch for.
if(NOT WS_RELEASE_COMMIT)
    execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}/.." rev-parse --short=12 HEAD
        OUTPUT_VARIABLE WS_RELEASE_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _ws_commit_rc
        ERROR_QUIET)
    if(NOT _ws_commit_rc EQUAL 0 OR WS_RELEASE_COMMIT STREQUAL "")
        message(FATAL_ERROR "wscore: git rev-parse --short=12 HEAD of ${CMAKE_CURRENT_SOURCE_DIR}/.. "
                "printed no commit; pass -DWS_RELEASE_COMMIT=<12 hex>")
    endif()
endif()
target_compile_definitions(wscore_tests PRIVATE "WS_RELEASE_COMMIT=\"${WS_RELEASE_COMMIT}\"")
# ws::test::TestStarted appends every PID a test records to WS_STARTED_RECORD,
# so that a process a killed test binary (a ctest timeout's SIGKILL; no
# destructor runs) could not stop is not lost: the last Handover test stops it
# and fails on it. The record must be empty when a test starts, or a test of
# this run would be blamed for an earlier run's leak. That is what the extra
# step per test does: wscore handover --launch --reset-started RECORD is the
# test's own command, written as the same add_test with that prefix, from the
# file gtest_discover_tests wrote, located here each configure (TEST_LAUNCHER
# does not reach this CMake's discovery: measured on CMake 4.4.3, the file
# carries no launcher). The file is <binary>[1]_tests.cmake beside the binary;
# a build directory configuring for the first time has none yet.
# Handover.LaunchedByLastTest holds the in-process half (the record is emptied,
# then the command is exec'd). The original tests stay as they are; a fresh
# build directory runs the launched ones, whose names the same discovered file
# gives ctest.
set(WS_TEST_TESTS_FILE "${CMAKE_CURRENT_BINARY_DIR}/wscore_tests[1]_tests.cmake")
if(NOT EXISTS "${WS_TEST_TESTS_FILE}")
    file(GLOB _ws_discovered_files "${CMAKE_CURRENT_BINARY_DIR}/wscore_tests*_tests.cmake")
    if(_ws_discovered_files)
        list(SORT _ws_discovered_files)
        list(GET _ws_discovered_files 0 WS_TEST_TESTS_FILE)
    endif()
endif()
set(_ws_launched "add_test(_wscore_tests_launched COMMAND true)\n")
if(EXISTS "${WS_TEST_TESTS_FILE}")
    # Each line CMake's own module wrote is "add_test([=[NAME]=]  EXE ARGS)"
    # (the 2 spaces are the module's; the [=[...]=] bracket keeps a NAME such
    # as a brace-typed parameter from being evaluated as a command argument).
    file(STRINGS "${WS_TEST_TESTS_FILE}" _ws_lines REGEX "^add_test\\(\\[=\\[")
    set(_ws_launched "")
    foreach(_line IN LISTS _ws_lines)
        if(_line MATCHES "^add_test\\(\\[=\\[([^]]+)\\]=\\]  [^ ]+ (.*)\\)$")
            string(APPEND _ws_launched "add_test(${CMAKE_MATCH_1} \"$<TARGET_FILE:wscore_handover>\" --launch --reset-started
                \"${WS_STARTED_RECORD}\" [==[${CMAKE_MATCH_2}]==])\n")
        endif()
    endforeach()
    list(LENGTH _ws_lines _ws_count)
    message(STATUS "wscore: ${_ws_count} tests run through wscore handover --launch")
endif()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/wscore_tests_launched.cmake" CONTENT "${_ws_launched}")
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${CMAKE_CURRENT_BINARY_DIR}/wscore_tests_launched.cmake")
gtest_discover_tests(wscore_tests DISCOVERY_TIMEOUT 60
    PROPERTIES ENVIRONMENT "TMPDIR=${WS_TEST_TMPDIR}")

# The refusal: a test binary started with no TMPDIR must fail the test that asks
# for a TempDir, naming the variable, not quietly use /tmp. ctest's environment
# is replaced here, which is also how a caller's TMPDIR stops mattering.
add_test(NAME CTest.NoTmpdirFailsWhenAsked
    COMMAND "${CMAKE_COMMAND}" -E env --unset=TMPDIR -- "$<TARGET_FILE:wscore_tests>"
        "--gtest_filter=TempDir.*")
set_tests_properties(CTest.NoTmpdirFailsWhenAsked PROPERTIES WILL_FAIL TRUE)
