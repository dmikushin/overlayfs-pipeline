// SPDX-License-Identifier: GPL-2.0-or-later
//
// The restore job (internal/engine/folder_restore_go.go runRestoreGoWith,
// planRestore, applyRestore): a folder whose store or lowers are gone is
// rebuilt on the published tip from the state its shadow recorded -- HEAD,
// index and working tree -- because the agent's repository went with the
// store.
//
// The plan is not read from a live view: the state is the shadow record's, and
// the upper is empty. The plan's difference is what the empty upper must
// receive to show the shadow's working tree over the new lower: --new-base's
// tree under T. Steps: plan into <plan>.tmp and rename it whole (a kill before
// the rename leaves nothing; a refusal wrote nothing into the upper), then
// apply it -- empty the work directory, write the entries and the record's
// exact mode bits, put HEAD and the index in the folder's git view, and set
// mtime = now on the files left. A rerun reads the plan and applies it again
// (idempotent), so a kill at any point after the rename is finished by the
// next run.
//
// The kill points are journalPoints()'s folder-rechain family at its restore
// sites (journalpoints.go:76, :79): folder-planned in run_restore, and
// folder-applying, folder-written, folder-applied in apply_restore.

#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/folder_restore_plan.hpp"
#include "core/folder_restore_state.hpp"
#include "core/journal_folder.hpp"

namespace ws {

/// A restore job's refusal, or its failure.
struct RestoreFailure {
    int errno_value = 0;
    std::string text;
    /// The job's stderr reason, when recording the restore's behaviour is
    /// refused (Go's readRestoreShadow's *restoreRefusal): that is the job's
    /// stderr line and its exit status is kRestoreRefusalExit (Go's exit 3).
    std::string refusal;
    /// Go's refusedError(err): the F1 sentence an apply's refused write
    /// carries. The caller prints it with the ruling and exits 2.
    std::string write_refusal;
};

/// The restore's git alternates: the folder's git view and the shadow
/// repository (restoreRunner.gitEnv, folder_restore_go.go:138-152), then the
/// folder's canonical and sent objects (folder_alternates). The plan's object
/// store is not among them: it is the run's GIT_OBJECT_DIRECTORY (git,
/// folder_restore.cpp), where git writes and reads the plan's commits and
/// trees. The folder's own repository is not among them either: Go's gitEnv
/// does not name it.
std::vector<std::string> restore_alternates(const FolderRecord &folder);

/// The restore's git view (buildFolderGitView), reached by the tests through
/// the same function the restore's runs build it with.
std::expected<std::string, IoError> build_restore_git_view(const FolderRecord &folder);

/// planRestore: steps 1-4 into <plan>.tmp, renamed whole into the plan
/// directory. RESTORE mounts no view: the state is the record's. OLD_BASE is
/// the store-loss record's old_base ("" for the shadow record's base).
std::expected<RestorePlan, RestoreFailure> plan_restore(const FolderRecord &folder, std::string_view old_base,
                                                        const ShadowSnapshot &shadow);

/// applyRestore: steps 5-6 from PLAN; idempotent, so a killed apply is
/// finished by running it again. The report is the job's line (Go's `report
/// json:"-"`, which runRestoreGo's encoder writes); the line's text is built
/// only after the apply's last kill point, as Go builds Go's tmpDir.
struct RestoreReport {
    // The plan's own fields: the report repeats them (applyRestore), and the
    // ones the rechain has too keep their keys.
    std::string head_before;
    std::string base;
    std::string shadow;
    std::string shadow_taken;
    std::string I;
    std::string i_tree;
    std::string W;
    std::string w_tree;
    std::string m_tree;
    std::string head;
    std::string t_tree;
    std::string index_tree;
    std::vector<std::pair<std::string, std::string>> modes;
    std::vector<std::string> head_conflicts;
    std::vector<std::string> conflicts;
    std::vector<std::string> gitlinks;
    std::vector<std::string> written;
    std::vector<std::string> deleted;
    std::vector<std::string> skipped_gitlinks;
    std::vector<std::string> touched;
};

/// encoding/json's Encoder of the report: the same Marshal of Go's map with
/// "resumed" added, plus the newline. run_restore returns this line.
std::string restore_job_line(const RestoreReport &report, bool resumed);

std::expected<RestoreReport, RestoreFailure> apply_restore(const FolderRecord &folder, const RestorePlan &plan,
                                                           std::string_view base);

/// The whole job: the report, one JSON object and a newline (os.Stdout), or a
/// refusal (exit kRestoreRefusalExit, the shadow cannot be read, or 2, an F1
/// refusal). The shadow is read before the git view is built, so a folder
/// that lost its store before its first shadow names that, not the view.
std::expected<std::string, RestoreFailure> run_restore(const FolderRecord &folder, std::string_view old_base);

/// The job's stderr and exit status (Go's runRestoreGoWith's errOut): a
/// shadow the restore cannot use is kRestoreRefusalExit with
/// "folder_rechain: <reason>", an F1 refusal is 2 with its sentence and Go's
/// os.Stderr line, and every other failure is 1 with its text (Go's
/// exitFailure). The statuses are exitCode's (main.go:185): a refusal and an
/// F1 refusal are not errno values, which is why they are named here.
struct RestoreJobStderr {
    std::string text;
    int status = 0;
};
std::expected<std::string, RestoreJobStderr> run_restore_job(const FolderRecord &folder, std::string_view old_base);

} // namespace ws
