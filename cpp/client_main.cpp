// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_client: the workspace program's request path. It dials
// $BUILD_SNAPSHOTTER_CONTROL (dial_control), sends one request, and exits with
// the daemon's reply exit — 75 and 128+signal included. A usage refusal from
// dial_control is exit 2 and does not connect.

#include "core/agent_client.hpp"
#include "core/control_client.hpp"
#include "core/child_env.hpp"
#include "core/git_source.hpp"
#include "core/goflag.hpp"
#include "core/json_go.hpp"
#include "core/modules.hpp"
#include "core/path_util.hpp"
#include "core/sha256.hpp"
#include "core/sysx.hpp"
#include "core/tar_writer.hpp"
#include "core/workspace_cache.hpp"
#include "core/workspace_record.hpp"

#include <yaml.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "sys/process.hpp"
#include "sys/stdfs.hpp"

extern char **environ;

namespace {

bool request_id(const std::string &arg) {
    if (arg.size() != 12) {
        return false;
    }
    for (const char c : arg) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

int workspace_error_exit = 2;

// Go's Main installs one process-wide cancel context for the whole program:
// signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
// (main.go:113-114). main() installs the handler once; a stop signal sets this
// flag, which every route reads through control_call_cancelled (a cancelled
// control call closes its connection and returns "context canceled",
// daemon.go:1599-1603) and through command_cancel_requested (the up -name
// waits and subprocesses).
volatile sig_atomic_t client_cancel_requested = 0;

void client_cancel_handler(int) {
    client_cancel_requested = 1;
}

// Atomic: workspace_release_folder turns cancellation off around the bridge's
// unlease (Go's context.Background(), workspace_bridge.go:221) while renewal
// threads of other leases read it.
std::atomic<bool> control_cancel_enabled{true};

bool command_cancel_requested() {
    return client_cancel_requested != 0;
}

bool control_call_cancelled() {
    return control_cancel_enabled.load(std::memory_order_relaxed) && client_cancel_requested != 0;
}

void install_client_cancel_handler() {
    struct sigaction action {};
    action.sa_handler = client_cancel_handler;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    (void)::sigaction(SIGINT, &action, nullptr);
    (void)::sigaction(SIGTERM, &action, nullptr);
}

// Go's logger.Info("cancelled", "after", err.Error(), "exit", code)
// (main.go:132): the same slog line as report_workspace_error, level INFO,
// with the after attribute before the exit code. OP is the command word
// setupLogging last named (workspace_command.go:61-89): folder, up, sweep,
// logs (service-logs), status, explain, config, list, head, agent, or
// workspace for the routes that do not re-run it (git, overlay, ps, down,
// rm, logs, run-container, up -name).
void report_workspace_cancelled(const std::string &after, int exit_code, std::string_view op = "workspace");

// Go's Main rule (main.go:126-134): a failure reaching the top level while the
// process-wide signal context is cancelled (ctx.Err() != nil) is reported as
// the level=INFO `cancelled` line with after=<error>; otherwise as the
// level=ERROR line. Daemon reply statuses (exitStatus) never come here: main
// returns their exit code directly.
void report_workspace_error(std::string message, int exit_code, std::string_view op = "workspace") {
    workspace_error_exit = exit_code;
    if (command_cancel_requested()) {
        report_workspace_cancelled(message, exit_code, op);
        return;
    }
    const std::string invocation = ws::control::new_request_id();
    std::fputs(ws::slog_text_line(message, {{"component", "workspace"}, {"op", std::string(op)},
        {"request", invocation}, {"invocation", invocation}, {"pid", std::to_string(::getpid())},
        {"exit", std::to_string(exit_code)}}).c_str(), stderr);
}

void report_cache_error(const ws::IoError &error, int exit_code = 1) {
    report_workspace_error(error.text.empty() ? error.to_string() : error.text, exit_code);
}

// A refusal printed before any command ran (the request flags main() parses
// itself): Go's Main reports it as the level=INFO `cancelled` line when the
// process-wide context is cancelled (main.go:128-132), otherwise this client
// keeps its plain message.
int refuse_plain(const std::string &message, int code, std::string_view op = "workspace") {
    if (command_cancel_requested()) {
        report_workspace_cancelled(message, code, op);
    } else {
        std::fprintf(stderr, "%s\n", message.c_str());
    }
    return code;
}

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::exit(refuse_plain("workspace: " + std::string(flag) + " needs a value", 2));
    }
    return argv[++i];
}

int open_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        std::exit(refuse_plain("workspace: open " + path + ": " + std::strerror(err), 1));
    }
    return fd;
}

constexpr std::string_view kWorkspaceUsage =
    "usage: workspace up -f FILE --name NAME [--bwrap BIN]\n"
    "       workspace git create NAME DIRECTORY [--git-root DIR]\n"
    "       workspace git ls\n"
    "       workspace git rm NAME\n"
    "       workspace overlay create NAME DIRECTORY [--git-root DIR]\n"
    "       workspace overlay ls\n"
    "       workspace overlay rm NAME\n"
    "       workspace cache create NAME SOCKET\n"
    "       workspace cache rm NAME\n"
    "       workspace ps\n"
    "       workspace down NAME\n"
    "       workspace rm NAME [--discard]\n"
    "       workspace logs NAME\n";

int workspace_cache_command(const std::vector<std::string> &argv) {
    if (argv.size() < 2) {
        report_workspace_error("missing argument 2 (see the usage)", 2);
        return 2;
    }
    if (argv[1] == "create") {
        if (argv.size() < 3) {
            report_workspace_error("missing argument 3 (see the usage)", 2);
            return 2;
        }
        if (argv.size() < 4) {
            report_workspace_error("missing argument 4 (see the usage)", 2);
            return 2;
        }
        if (argv.size() > 4) {
            report_workspace_error("unexpected argument " + ws::go_quote(argv[4]), 2);
            return 2;
        }
        auto result = ws::workspace_cache_create(argv[2], argv[3]);
        if (!result) {
            report_cache_error(result.error());
            return 1;
        }
        std::fputs(result->c_str(), stdout);
        return 0;
    }
    if (argv[1] == "rm") {
        if (argv.size() < 3) {
            report_workspace_error("missing argument 3 (see the usage)", 2);
            return 2;
        }
        if (argv.size() > 3) {
            report_workspace_error("unexpected argument " + ws::go_quote(argv[3]), 2);
            return 2;
        }
        auto result = ws::workspace_cache_rm(argv[2]);
        if (!result) {
            report_cache_error(result.error());
            return 1;
        }
        std::fputs(result->c_str(), stdout);
        return 0;
    }
    report_workspace_error("unknown cache command " + ws::go_quote(argv[1]), 2);
    return 2;
}

void rewrite_client_argv(std::vector<std::string> &argv) {
    if (argv.empty() || (argv[0] != "down" && argv[0] != "config" && argv[0] != "logs")) {
        return;
    }
    std::vector<std::string> rewritten{argv[0]};
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (argv[0] == "logs" && request_id(arg)) {
            rewritten.push_back(arg);
        } else if (!arg.starts_with('-')) {
            rewritten.push_back("-project");
            rewritten.push_back(arg);
        } else {
            rewritten.push_back(arg);
        }
    }
    argv = std::move(rewritten);
}

bool flag_before(const std::vector<std::string> &args, std::string_view name) {
    for (const std::string &arg : args) {
        if (arg == "--") {
            return false;
        }
        const std::size_t first = arg.find_first_not_of('-');
        const std::string_view bare = first == std::string::npos ? std::string_view{} : std::string_view(arg).substr(first);
        if (bare != arg && (bare == name || (bare.starts_with(name) && bare.size() > name.size() && bare[name.size()] == '='))) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> tail(const std::vector<std::string> &argv) {
    return {argv.begin() + 1, argv.end()};
}

bool full_hex_object_id(const std::string &value) {
    if (value.size() != 40) {
        return false;
    }
    for (const char c : value) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::string git_commit(const std::string &revision) {
    int pipefd[2] = {-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        return {};
    }
    const pid_t child = ::fork();
    if (child == 0) {
        if (::setsid() < 0) ::_exit(127);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        ::execlp("git", "git", "rev-parse", "--verify", (revision + "^{commit}").c_str(), nullptr);
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string output;
    char buf[128];
    for (ssize_t n; (n = ::read(pipefd[0], buf, sizeof buf)) > 0;) {
        output.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    if (child < 0 || ::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || output.size() != 41 || output.back() != '\n') {
        return {};
    }
    output.pop_back();
    return output;
}


int spool_bytes(std::string_view bytes, std::string_view name, std::string &error) {
    const char *tmpdir = std::getenv("TMPDIR");
    const std::string dir = tmpdir == nullptr || *tmpdir == '\0' ? "/tmp" : tmpdir;
    const int fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "client: spool " + std::string(name) + " in " + dir + " (TMPDIR): open an unnamed file (O_TMPFILE): " +
                ws::go_errno_text(errno);
        return -1;
    }
    const ssize_t wrote = ::write(fd, bytes.data(), bytes.size());
    if (wrote != static_cast<ssize_t>(bytes.size()) || ::lseek(fd, 0, SEEK_SET) < 0) {
        const int saved = wrote != static_cast<ssize_t>(bytes.size()) ? (wrote < 0 ? errno : EIO) : errno;
        ::close(fd);
        error = "client: spool " + std::string(name) + " in " + dir + " (TMPDIR): " + ws::go_errno_text(saved);
        return -1;
    }
    return fd;
}

void write_stderr_text(std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(STDERR_FILENO, text.data(), text.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Go's workspace_git.go / project.go:clientUp errors. exit_code mirrors Go's
// exitCode: a usageError is 2, an *exec.ExitError keeps its positive status,
// and every other failure is 1.
struct Failure {
    std::string message;
    int exit_code = 1;
};

int report_failure(const Failure &failure) {
    report_workspace_error(failure.message, failure.exit_code);
    return failure.exit_code;
}

std::string flag_failure_output(const ws::goflag::FlagSet &flags);

std::string exit_status_text(int code) {
    return code < 0 ? "signal: killed" : "exit status " + std::to_string(code);
}

std::string temp_directory() {
    const std::string configured = ws::sysx::get_env("TMPDIR");
    return configured.empty() ? "/tmp" : configured;
}

std::string read_fd_all(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

// workspaceCall (workspace_call.go): one request with its standard output
// captured in a temporary file, returning what it printed and its exit code.
struct WorkspaceCallResult {
    std::string out;
    int code = 0;
    std::optional<Failure> error;
};

WorkspaceCallResult workspace_call(const std::vector<std::string> &argv) {
    WorkspaceCallResult result;
    const std::string dir = temp_directory();
    std::string pattern = dir + "/workspace-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data());
    if (fd < 0) {
        result.error = Failure{"open " + pattern + ": " + ws::go_errno_text(errno), 1};
        return result;
    }
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    const std::string path(name.data());
    ::unlink(path.c_str());
    ws::control::Call request;
    request.argv = argv;
    request.stdout_fd = fd;
    request.cancelled = &control_call_cancelled;
    const ws::control::Outcome outcome = ws::control::call(request);
    if (outcome.usage) {
        ::close(fd);
        result.error = Failure{outcome.error, 2};
        return result;
    }
    if (!outcome.replied) {
        ::close(fd);
        result.error = Failure{outcome.error, 1};
        return result;
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        const int err = errno;
        ::close(fd);
        result.error = Failure{"seek " + path + ": " + ws::go_errno_text(err), 1};
        return result;
    }
    result.code = outcome.exit_code;
    result.out = read_fd_all(fd);
    ::close(fd);
    return result;
}

// workspaceService (workspace.go): `folder -op ARGS` through the daemon, its
// standard output required to be one JSON document.
struct ServiceResult {
    std::string raw;
    std::optional<Failure> failure;
};

ServiceResult workspace_service(const std::vector<std::string> &args) {
    ServiceResult result;
    std::vector<std::string> argv{"folder", "-op"};
    argv.insert(argv.end(), args.begin(), args.end());
    std::string joined;
    for (const std::string &arg : args) {
        if (!joined.empty()) {
            joined.push_back(' ');
        }
        joined += arg;
    }
    const WorkspaceCallResult call = workspace_call(argv);
    if (call.error) {
        result.failure = Failure{"workspace: `folder " + joined + "`: " + call.error->message, call.error->exit_code};
        return result;
    }
    if (call.code != 0) {
        result.failure = Failure{"workspace: `folder " + joined + "` failed (exit " + std::to_string(call.code) + "): " +
                                     ws::trim_space(call.out),
                                 1};
        return result;
    }
    if (!ws::json::parse(call.out)) {
        result.failure = Failure{"workspace: `folder " + joined + "` printed no JSON: " + ws::go_quote(call.out), 1};
        return result;
    }
    result.raw = call.out;
    return result;
}

// workspaceFolderLease (workspace.go): the `lease` field of a folder view; the
// JSON decoder rejects a wrong type even though only its presence is read.
// leaseView carries the holder's pid and whether it is live.
struct FolderLease {
    int64_t pid = 0;
    bool live = false;
};

// workspaceFolderShadow (workspace.go): the folder's last shadow, from which
// `rm` reads whether the upper holds work.
struct FolderShadow {
    bool clean = false;
    std::vector<std::string> git_work;
    std::vector<std::string> ignored_work;
};

// workspaceFolderView.Changes (overlayChanges): an overlay folder's work, read
// from its upper at this request.
struct FolderChanges {
    bool clean = false;
    std::vector<std::string> paths;
    std::string error;
};

struct FolderView {
    std::string id;
    std::string project;
    std::string mount;
    bool has_lease = false;
    FolderLease lease;
    bool has_shadow = false;
    FolderShadow shadow;
    std::optional<FolderChanges> changes; // nil for a git folder
};

struct FoldersResult {
    std::map<std::string, FolderView> folders;
    std::optional<Failure> failure;
};

std::string json_type_name(const ws::json::Value &value) {
    switch (value.kind()) {
    case ws::json::Value::Kind::Null:
        return "null";
    case ws::json::Value::Kind::Bool:
    case ws::json::Value::Kind::Int:
        return "number";
    case ws::json::Value::Kind::String:
        return "string";
    case ws::json::Value::Kind::Array:
    case ws::json::Value::Kind::Object:
        return "value";
    }
    return "value";
}

bool json_number_fits_int64(const ws::json::Value &value) {
    if (value.kind() != ws::json::Value::Kind::Int) {
        return false;
    }
    const std::string &text = value.number_text();
    if (text.empty()) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    (void)std::strtoll(text.c_str(), &end, 10);
    return errno == 0 && end != nullptr && *end == '\0';
}

std::string json_unmarshal_kind(const ws::json::Value &value) {
    switch (value.kind()) {
    case ws::json::Value::Kind::Null:
        return "null";
    case ws::json::Value::Kind::Bool:
        return "bool";
    case ws::json::Value::Kind::Int:
        if (json_number_fits_int64(value)) {
            return "number";
        }
        return "number " + value.number_text();
    case ws::json::Value::Kind::String:
        return "string";
    case ws::json::Value::Kind::Array:
        return "array";
    case ws::json::Value::Kind::Object:
        return "object";
    }
    return "null";
}

// Go encoding/json struct field matching (the copy workspace_record.cpp uses):
// one rune's fold for field names; ASCII letters fold to lower case, U+212A
// KELVIN SIGN folds to 'k' and U+017F LATIN SMALL LETTER LONG S to 's'.
unsigned json_fold_rune(unsigned r) {
    if (r >= 'A' && r <= 'Z') {
        return r + ('a' - 'A');
    }
    if (r == 0x212a) {
        return 'k';
    }
    if (r == 0x017f) {
        return 's';
    }
    return r;
}

// utf8.DecodeRune: one rune at AT, or U+FFFD of width 1 for a malformed byte.
void json_decode_utf8(std::string_view s, std::size_t at, unsigned &rune, std::size_t &width) {
    const auto lead = static_cast<unsigned char>(s[at]);
    if (lead < 0x80) {
        rune = lead;
        width = 1;
        return;
    }
    std::size_t need = 0;
    if ((lead & 0xe0) == 0xc0) {
        need = 2;
    } else if ((lead & 0xf0) == 0xe0) {
        need = 3;
    } else if ((lead & 0xf8) == 0xf0) {
        need = 4;
    }
    if (need == 0 || at + need > s.size()) {
        rune = 0xfffd;
        width = 1;
        return;
    }
    unsigned cp = lead & (need == 2 ? 0x1f : need == 3 ? 0x0f : 0x07);
    for (std::size_t k = 1; k < need; ++k) {
        const auto next = static_cast<unsigned char>(s[at + k]);
        if ((next & 0xc0) != 0x80) {
            rune = 0xfffd;
            width = 1;
            return;
        }
        cp = (cp << 6) | (next & 0x3f);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) {
        rune = 0xfffd;
        width = 1;
        return;
    }
    rune = cp;
    width = need;
}

// strings.EqualFold(KEY, NAME) for one of the ASCII field names here.
bool json_equal_fold(std::string_view key, std::string_view name) {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < key.size() && j < name.size()) {
        unsigned kr = 0;
        std::size_t width = 0;
        json_decode_utf8(key, i, kr, width);
        if (json_fold_rune(kr) != json_fold_rune(static_cast<unsigned char>(name[j]))) {
            return false;
        }
        i += width;
        ++j;
    }
    return i == key.size() && j == name.size();
}

// The field of GO struct decoding: a key matches its JSON name exactly or
// case-insensitively, and the last matching occurrence in the object wins
// (measured with Go 1.27 encoding/json).
const ws::json::Value *json_struct_field(const ws::json::Value &object, std::string_view key) {
    if (!object.is_object()) {
        return nullptr;
    }
    const ws::json::Value *found = nullptr;
    for (const auto &entry : object.object()) {
        if (json_equal_fold(entry.first, key)) {
            found = &entry.second;
        }
    }
    return found;
}

FoldersResult workspace_folders() {
    FoldersResult result;
    const ServiceResult service = workspace_service({"ls", "-json"});
    if (service.failure) {
        result.failure = service.failure;
        return result;
    }
    const auto parsed = ws::json::parse(service.raw);
    if (!parsed) {
        result.failure = Failure{"json: " + parsed.error(), 1};
        return result;
    }
    const ws::json::Value *list = nullptr;
    if (parsed->is_object()) {
        list = parsed->field("folders");
    } else if (!parsed->is_null()) {
        result.failure = Failure{"json: cannot unmarshal " + json_type_name(*parsed) + " into Go value of type struct { Folders []*engine.workspaceFolderView \"json:\\\"folders\\\"\" }", 1};
        return result;
    }
    if (list == nullptr || list->is_null()) {
        return result;
    }
    if (!list->is_array()) {
        result.failure = Failure{"json: cannot unmarshal " + json_type_name(*list) + " into Go struct field .folders of type []*engine.workspaceFolderView", 1};
        return result;
    }
    const std::vector<ws::json::Value> &items = list->array();
    for (std::size_t index = 0; index < items.size(); ++index) {
        const ws::json::Value &item = items[index];
        if (item.is_null()) {
            continue;
        }
        if (!item.is_object()) {
            result.failure = Failure{"json: cannot unmarshal " + json_type_name(item) + " into Go value of type engine.workspaceFolderView", 1};
            return result;
        }
        const std::string prefix = ".folders." + std::to_string(index) + ".";
        FolderView view;
        for (const auto &[key, target] : {std::pair{"id", &view.id}, std::pair{"project", &view.project},
                                          std::pair{"mount", &view.mount}}) {
            const ws::json::Value *value = item.field(key);
            if (value == nullptr || value->is_null()) {
                continue;
            }
            if (value->kind() != ws::json::Value::Kind::String) {
                result.failure = Failure{"json: cannot unmarshal " + json_type_name(*value) +
                                             " into Go struct field " + prefix + key + " of type string", 1};
                return result;
            }
            *target = value->str();
        }
        // The lease and shadow Go's workspaceFolderView carries: both are
        // pointers, so null or absent stay nil and only a non-null object is
        // read.
        const auto field_error = [&](const ws::json::Value &value, const std::string &field,
                                     std::string_view type) {
            return Failure{"json: cannot unmarshal " + json_unmarshal_kind(value) + " into Go struct field .folders." +
                               std::to_string(index) + field + " of type " + std::string(type),
                           1};
        };
        if (const ws::json::Value *lease = item.field("lease"); lease != nullptr && !lease->is_null()) {
            if (!lease->is_object()) {
                result.failure = field_error(*lease, ".lease", "engine.workspaceFolderLease");
                return result;
            }
            view.has_lease = true;
            if (const ws::json::Value *pid = lease->field("pid"); pid != nullptr && !pid->is_null()) {
                if (!json_number_fits_int64(*pid)) {
                    result.failure = field_error(*pid, ".lease.pid", "int");
                    return result;
                }
                view.lease.pid = pid->integer();
            }
            if (const ws::json::Value *live = lease->field("live"); live != nullptr && !live->is_null()) {
                if (live->kind() != ws::json::Value::Kind::Bool) {
                    result.failure = field_error(*live, ".lease.live", "bool");
                    return result;
                }
                view.lease.live = live->boolean();
            }
        }
        if (const ws::json::Value *shadow = item.field("shadow"); shadow != nullptr && !shadow->is_null()) {
            if (!shadow->is_object()) {
                result.failure = field_error(*shadow, ".shadow", "engine.workspaceFolderShadow");
                return result;
            }
            view.has_shadow = true;
            if (const ws::json::Value *clean = shadow->field("clean"); clean != nullptr && !clean->is_null()) {
                if (clean->kind() != ws::json::Value::Kind::Bool) {
                    result.failure = field_error(*clean, ".shadow.clean", "bool");
                    return result;
                }
                view.shadow.clean = clean->boolean();
            }
            for (const auto &[key, target] : {std::pair{"git_work", &view.shadow.git_work},
                                              std::pair{"ignored_work", &view.shadow.ignored_work}}) {
                const ws::json::Value *list_value = shadow->field(key);
                if (list_value == nullptr || list_value->is_null()) {
                    continue;
                }
                if (!list_value->is_array()) {
                    result.failure = field_error(*list_value, std::string(".shadow.") + key, "[]string");
                    return result;
                }
                std::vector<std::string> values;
                for (std::size_t element = 0; element < list_value->array().size(); ++element) {
                    const ws::json::Value &item_value = list_value->array()[element];
                    if (item_value.kind() != ws::json::Value::Kind::String) {
                        // Go's decoder names the slice element path without the
                        // "Go struct field" prefix (measured on Go 1.27).
                        result.failure = Failure{"json: cannot unmarshal " + json_unmarshal_kind(item_value) +
                                                     " into .folders." + std::to_string(index) + ".shadow." + key +
                                                     "." + std::to_string(element) + " of type string",
                                                 1};
                        return result;
                    }
                    values.push_back(item_value.str());
                }
                *target = std::move(values);
            }
        }
        if (const ws::json::Value *changes = item.field("changes"); changes != nullptr && !changes->is_null()) {
            if (!changes->is_object()) {
                result.failure = field_error(*changes, ".changes", "engine.overlayChanges");
                return result;
            }
            FolderChanges said;
            if (const ws::json::Value *clean = changes->field("clean"); clean != nullptr && !clean->is_null()) {
                if (clean->kind() != ws::json::Value::Kind::Bool) {
                    result.failure = field_error(*clean, ".changes.clean", "bool");
                    return result;
                }
                said.clean = clean->boolean();
            }
            if (const ws::json::Value *paths = changes->field("paths"); paths != nullptr && !paths->is_null()) {
                if (!paths->is_array()) {
                    result.failure = field_error(*paths, ".changes.paths", "[]string");
                    return result;
                }
                for (std::size_t element = 0; element < paths->array().size(); ++element) {
                    const ws::json::Value &path = paths->array()[element];
                    if (path.kind() != ws::json::Value::Kind::String) {
                        result.failure = Failure{"json: cannot unmarshal " + json_unmarshal_kind(path) + " into .folders." +
                                                     std::to_string(index) + ".changes.paths." + std::to_string(element) +
                                                     " of type string",
                                                 1};
                        return result;
                    }
                    said.paths.push_back(path.str());
                }
            }
            if (const ws::json::Value *error = changes->field("error"); error != nullptr && !error->is_null()) {
                if (error->kind() != ws::json::Value::Kind::String) {
                    result.failure = field_error(*error, ".changes.error", "string");
                    return result;
                }
                said.error = error->str();
            }
            view.changes = std::move(said);
        }
        result.folders[view.id] = std::move(view);
    }
    return result;
}

// workspaceGitNames: the daemon's `project` list, one name per line, sorted.
struct NamesResult {
    std::vector<std::string> names;
    std::optional<Failure> failure;
};

NamesResult workspace_git_names() {
    NamesResult result;
    const WorkspaceCallResult call = workspace_call({"project"});
    if (call.error) {
        result.failure = Failure{"workspace: listing the gits: " + call.error->message, call.error->exit_code};
        return result;
    }
    if (call.code != 0) {
        result.failure = Failure{"workspace: listing the gits: `project` failed (exit " + std::to_string(call.code) +
                                     "): " + ws::trim_space(call.out),
                                 1};
        return result;
    }
    for (std::size_t at = 0; at <= call.out.size();) {
        const std::size_t nl = call.out.find('\n', at);
        const std::string_view line(call.out.data() + at, (nl == std::string::npos ? call.out.size() : nl) - at);
        const std::string name = ws::trim_space(line);
        if (!name.empty()) {
            result.names.push_back(name);
        }
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    std::sort(result.names.begin(), result.names.end());
    return result;
}

// workspaceContainersWithFolder: the caller's container records whose
// attachment names FOLDER, by container name.
std::vector<std::string> workspace_containers_with_folder(const std::string &folder) {
    std::vector<std::string> names;
    const auto dir = ws::workspace_state_dir();
    if (!dir) {
        return names;
    }
    const auto entries = ovl::sys::stdfs::read_dir(*dir);
    if (!entries) {
        return names;
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        const std::string &filename = entry.name;
        if (filename.size() < 5 || filename.compare(filename.size() - 5, 5, ".json") != 0) {
            continue;
        }
        const auto record = ws::load_workspace_record(filename.substr(0, filename.size() - 5));
        if (!record || !*record) {
            continue;
        }
        for (const ws::WorkspaceAttachment &attachment : (*record)->attachments) {
            if (attachment.folder == folder) {
                names.push_back((*record)->name);
            }
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool name_ok(std::string_view name, std::size_t limit) {
    if (name.empty() || name.size() > limit) {
        return false;
    }
    const auto ok = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; };
    if (!((name[0] >= 'a' && name[0] <= 'z') || (name[0] >= '0' && name[0] <= '9'))) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), ok);
}

constexpr std::string_view kProjectNameRule =
    "^[a-z0-9][a-z0-9-]{0,63}$ (a-z, 0-9 and '-', at most 64 characters)";

std::string join_strings(const std::vector<std::string> &items, std::string_view separator) {
    std::string out;
    for (const std::string &item : items) {
        if (!out.empty()) {
            out.append(separator);
        }
        out += item;
    }
    return out;
}

int workspace_git_ls() {
    const NamesResult names = workspace_git_names();
    if (names.failure) {
        return report_failure(*names.failure);
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    std::map<std::string, int> counts;
    for (const auto &[id, folder] : folders.folders) {
        (void)id;
        counts[folder.project]++;
    }
    std::fputs("NAME\tATTACHMENTS\n", stdout);
    for (const std::string &name : names.names) {
        std::fprintf(stdout, "%s\t%d\n", name.c_str(), counts[name]);
    }
    return 0;
}

int workspace_git_rm(const std::string &name) {
    if (!name_ok(name, 64)) {
        report_workspace_error("workspace: git rm: name " + ws::go_quote(name) + " must match " +
                                   std::string(kProjectNameRule),
                               2);
        return 2;
    }
    const NamesResult names = workspace_git_names();
    if (names.failure) {
        return report_failure(*names.failure);
    }
    if (std::find(names.names.begin(), names.names.end(), name) == names.names.end()) {
        report_workspace_error("workspace: git " + name + " does not exist", 1);
        return 1;
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    std::vector<std::string> refs;
    for (const auto &[id, folder] : folders.folders) {
        if (folder.project != name) {
            continue;
        }
        const std::vector<std::string> containers = workspace_containers_with_folder(id);
        if (!containers.empty()) {
            refs.push_back("folder " + id + " (container " + join_strings(containers, ", ") + ")");
        } else {
            refs.push_back("folder " + id);
        }
    }
    std::sort(refs.begin(), refs.end());
    if (!refs.empty()) {
        report_workspace_error("workspace: git " + name + " is still referenced: " + join_strings(refs, "; ") +
                                   "; remove those containers first (workspace rm NAME [--discard])",
                               1);
        return 1;
    }
    const WorkspaceCallResult down = workspace_call({"down", "-project", name, "-purge"});
    if (down.error) {
        return report_failure(
            Failure{"workspace: removing git " + name + ": " + down.error->message, down.error->exit_code});
    }
    if (down.code != 0) {
        report_workspace_error("workspace: removing git " + name + ": `down -project " + name + " -purge` failed (exit " +
                                   std::to_string(down.code) + "): " + ws::trim_space(down.out),
                               1);
        return 1;
    }
    const std::string removed = "git " + name + " removed: " + ws::trim_space(down.out) + "\n";
    std::fwrite(removed.data(), 1, removed.size(), stdout);
    return 0;
}

// Go's os.MkdirAll(dir, 0700), returning the PathError text Go gives when a
// component is not a directory or cannot be made (os/path.go:19-65).
std::string go_mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == ".") {
        return {};
    }
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return {};
        }
        return ws::go_path_error("mkdir", path, ENOTDIR);
    }
    std::ptrdiff_t i = static_cast<std::ptrdiff_t>(path.size()) - 1;
    while (i >= 0 && path[static_cast<std::size_t>(i)] == '/') {
        --i;
    }
    while (i >= 0 && path[static_cast<std::size_t>(i)] != '/') {
        --i;
    }
    if (i < 0) {
        i = 0;
    }
    const std::string parent = path.substr(0, static_cast<std::size_t>(i));
    if (!parent.empty()) {
        const std::string error = go_mkdir_all_0700(parent);
        if (!error.empty()) {
            return error;
        }
    }
    if (::mkdir(path.c_str(), 0700) == 0) {
        return {};
    }
    const int err = errno;
    struct stat lst {};
    if (::lstat(path.c_str(), &lst) == 0 && S_ISDIR(lst.st_mode)) {
        return {};
    }
    return ws::go_path_error("mkdir", path, err);
}

// workspaceRuntimeDir ($XDG_RUNTIME_DIR, else /run/user/UID, with
// overlayfs-workspace). workspaceGitCreate discards this call's error in Go
// (the err from `runtime, err :=` is overwritten in the if below), so the
// path is returned whether or not the directory could be made.
std::string workspace_runtime_dir(std::string *mkdir_error = nullptr) {
    std::string base = ws::sysx::get_env("XDG_RUNTIME_DIR");
    if (base.empty()) {
        base = "/run/user/" + std::to_string(::getuid());
    }
    const std::string dir = ws::clean_path(ws::join_path(base, "overlayfs-workspace"));
    const std::string error = go_mkdir_all_0700(dir);
    if (mkdir_error != nullptr) {
        *mkdir_error = error;
    }
    return dir;
}

struct GitOutputResult {
    bool ok = true;
    std::string out;
    Failure failure;
};

// gitOutput (project.go): git ARGS run with the working directory DIR and
// stderr passed through to the caller's stderr.
GitOutputResult git_output_in(const std::string &dir, const std::vector<std::string> &args) {
    GitOutputResult result;
    auto spawned = ws::sysx::spawn_piped_session("git", args, {}, dir, false);
    if (!spawned) {
        result.ok = false;
        const int err = spawned.error();
        if (err == ENOENT) {
            result.failure = Failure{"exec: \"git\": executable file not found in $PATH", 1};
        } else {
            result.failure = Failure{"fork/exec git: " + ws::go_errno_text(err), 1};
        }
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    std::string out;
    std::string err;
    std::thread out_reader([&] { out = read_fd_all(child.stdout_read.as_raw_fd()); });
    std::thread err_reader([&] { err = read_fd_all(child.stderr_read.as_raw_fd()); });
    out_reader.join();
    err_reader.join();
    const auto waited = ovl::sys::wait(child.pid);
    const int code = waited ? *waited : 127;
    // Go's gitOutput sets cmd.Stderr = os.Stderr (project.go ~761-763): git's
    // stderr passes through on success as well as on failure.
    write_stderr_text(err);
    if (code == 0) {
        result.out = ws::trim_space(out);
        return result;
    }
    result.ok = false;
    result.failure = Failure{"git " + join_strings(args, " ") + ": " + exit_status_text(code), code > 0 ? code : 1};
    return result;
}

void close_extra_fds(ws::control::Call &request) {
    for (int fd : request.extra_fds) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    request.extra_fds.clear();
}

// clientUp's local half (project.go:clientUp): parse the flags, open the
// project file, and with --source prepare the objects and modules streams.
// On success REQUEST carries the descriptors the daemon reads; the caller
// owns them.
std::optional<Failure> prepare_client_up(const std::vector<std::string> &args, ws::control::Call &request) {
    ws::goflag::FlagSet flags("up", ws::goflag::ErrorHandling::ContinueOnError);
    flags.String("f", "overlayfs-pipeline.yml", "project file");
    flags.String("source", "", "repository whose HEAD becomes the source of a new project, or fast-forwards an existing one");
    flags.String("dir", "", "directory for the project file's relative paths (default: the working directory)");
    if (!flags.Parse(args)) {
        const std::string text = flag_failure_output(flags);
        std::fwrite(text.data(), 1, text.size(), stderr);
        return Failure{flags.error(), 2};
    }
    const std::string file = flags.StringValue("f");
    const std::string source = flags.StringValue("source");
    const std::string dir = flags.StringValue("dir");
    const auto local = [&](const std::string &path) {
        return !dir.empty() && !path.starts_with('/') ? ws::clean_path(dir + "/" + path) : path;
    };
    const int fd = ::open(local(file).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return Failure{"client: read project file: " + ws::go_path_error("open", local(file), errno), 1};
    }
    request.argv = {"up", "-file-fd", "3"};
    request.extra_fds.push_back(fd);
    if (!source.empty()) {
        const std::string source_dir = local(source);
        const GitOutputResult resolved = git_output_in(source_dir, {"rev-parse", "--verify", "HEAD^{commit}"});
        if (!resolved.ok) {
            close_extra_fds(request);
            return resolved.failure;
        }
        const std::string tip = resolved.out;
        const ws::GitCaptured packed =
            ws::git_capture({"-C", source_dir, "pack-objects", "--stdout", "--revs", "--thin", "-q"}, tip + "\n");
        // Go's packObjects also passes the child's stderr through always
        // (pack.Stderr = os.Stderr).
        write_stderr_text(packed.err);
        if (packed.code != 0) {
            close_extra_fds(request);
            return Failure{"client: prepare objects: " + exit_status_text(packed.code), packed.code > 0 ? packed.code : 1};
        }
        std::string error;
        const int objects = spool_bytes(packed.out, "objects", error);
        if (objects < 0) {
            close_extra_fds(request);
            return Failure{error, 1};
        }
        const auto modules_bytes = ws::module_packs(source_dir, tip, "");
        if (!modules_bytes) {
            ::close(objects);
            close_extra_fds(request);
            return Failure{modules_bytes.error().to_string(), 1};
        }
        const int modules = spool_bytes(*modules_bytes, "modules", error);
        if (modules < 0) {
            ::close(objects);
            close_extra_fds(request);
            return Failure{error, 1};
        }
        request.argv.insert(request.argv.end(), {"-objects-fd", "4", "-modules-fd", "5", "-tip", tip});
        request.extra_fds.push_back(objects);
        request.extra_fds.push_back(modules);
    }
    return std::nullopt;
}

std::string trim_right_slashes(std::string text) {
    while (!text.empty() && text.back() == '/') {
        text.pop_back();
    }
    return text;
}

bool go_abs(const std::string &path, std::string &out) {
    if (!path.empty() && path.front() == '/') {
        out = ws::clean_path(path);
        return true;
    }
    std::vector<char> buf(4096);
    while (::getcwd(buf.data(), buf.size()) == nullptr) {
        if (errno == ERANGE) {
            buf.resize(buf.size() * 2);
            continue;
        }
        return false;
    }
    out = ws::clean_path(std::string(buf.data()) + "/" + path);
    return true;
}

int workspace_git_create(const std::string &git_root, const std::vector<std::string> &args) {
    if (args.size() != 2) {
        report_workspace_error("workspace: git create takes NAME DIRECTORY", 2);
        return 2;
    }
    const std::string name = args[0];
    const std::string dir = args[1];
    if (!name_ok(name, 48)) {
        report_workspace_error("workspace: git name " + ws::go_quote(name) + " must match " +
                                   std::string(kProjectNameRule),
                               2);
        return 2;
    }
    if (git_root.empty()) {
        report_workspace_error("workspace: git create needs the git root (--git-root or WORKSPACE_GIT_ROOT): a directory "
                               "under the service's project_paths where the git's build path is made",
                               2);
        return 2;
    }
    const std::string root = trim_right_slashes(git_root);
    std::string src;
    if (!go_abs(dir, src)) {
        report_workspace_error("workspace: git create: " + dir + ": getwd: " + ws::go_errno_text(errno), 2);
        return 2;
    }
    struct stat st {};
    if (::stat(src.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        report_workspace_error("workspace: git create: " + src + " is not a directory", 2);
        return 2;
    }
    const std::string runtime = workspace_runtime_dir();
    const std::string file = runtime + "/git-" + name + "-" + std::to_string(::getpid()) + ".yml";
    const std::string body = "version: 1\nproject: " + name + "\npath: " + root + "/" + name + "\n";
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        report_workspace_error("git create: write " + file + ": " + ws::go_path_error("open", file, errno), 1);
        return 1;
    }
    const ssize_t wrote = ::write(fd, body.data(), body.size());
    const int write_err = wrote == static_cast<ssize_t>(body.size()) ? 0 : (wrote < 0 ? errno : EIO);
    ::close(fd);
    if (write_err != 0) {
        report_workspace_error("git create: write " + file + ": " + ws::go_path_error("write", file, write_err), 1);
        return 1;
    }
    ws::control::Call request;
    const std::optional<Failure> failure = prepare_client_up({"-f", file, "--source", src, "--dir", src}, request);
    if (failure) {
        (void)::unlink(file.c_str());
        return report_failure(*failure);
    }
    request.cancelled = &control_call_cancelled;
    const ws::control::Outcome outcome = ws::control::call(request);
    close_extra_fds(request);
    (void)::unlink(file.c_str());
    if (outcome.usage) {
        return report_failure(Failure{outcome.error, 2});
    }
    if (!outcome.replied) {
        return report_failure(Failure{outcome.error, 1});
    }
    return outcome.exit_code;
}

int workspace_git_command(const std::vector<std::string> &full_args) {
    if (full_args.empty() || full_args[0] != "git") {
        report_workspace_error("unknown workspace command " + ws::go_quote(full_args.empty() ? "" : full_args[0]), 2);
        return 2;
    }
    const std::vector<std::string> args(full_args.begin() + 1, full_args.end());
    std::string git_root = ws::sysx::get_env("WORKSPACE_GIT_ROOT");
    std::vector<std::string> rest;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--git-root") {
            if (i + 1 == args.size()) {
                report_workspace_error("workspace: --git-root takes a directory", 2);
                return 2;
            }
            git_root = args[++i];
        } else if (arg.starts_with("--git-root=")) {
            git_root = arg.substr(std::string("--git-root=").size());
        } else {
            rest.push_back(arg);
        }
    }
    if (rest.size() == 1 && rest[0] == "ls") {
        return workspace_git_ls();
    }
    if (rest.size() == 2 && rest[0] == "rm") {
        return workspace_git_rm(rest[1]);
    }
    if (rest.size() >= 1 && rest[0] == "create") {
        return workspace_git_create(git_root, std::vector<std::string>(rest.begin() + 1, rest.end()));
    }
    report_workspace_error("workspace: git takes create NAME DIRECTORY, ls, or rm NAME", 2);
    return 2;
}

// workspaceOverlayNames (workspace_overlay.go): every overlay base the service
// holds, in name order. `project` lists every name, then `project -project
// NAME` says which are of this kind; a per-name failure is skipped.
NamesResult workspace_overlay_names() {
    NamesResult result;
    const WorkspaceCallResult call = workspace_call({"project"});
    if (call.error || call.code != 0) {
        const std::string detail = call.error ? call.error->message : "<nil>";
        result.failure = Failure{"workspace: listing the overlays: " + detail, 1};
        return result;
    }
    std::vector<std::string> names;
    for (std::size_t at = 0; at <= call.out.size();) {
        const std::size_t nl = call.out.find('\n', at);
        const std::string_view line(call.out.data() + at, (nl == std::string::npos ? call.out.size() : nl) - at);
        const std::string name = ws::trim_space(line);
        if (!name.empty()) {
            names.push_back(name);
        }
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    std::vector<std::string> overlays;
    for (const std::string &name : names) {
        const WorkspaceCallResult record = workspace_call({"project", "-project", name});
        if (record.error || record.code != 0) {
            continue;
        }
        for (std::size_t at = 0; at <= record.out.size();) {
            const std::size_t nl = record.out.find('\n', at);
            const std::string_view line(record.out.data() + at,
                                        (nl == std::string::npos ? record.out.size() : nl) - at);
            if (ws::trim_space(line) == "kind=overlay") {
                overlays.push_back(name);
                break;
            }
            if (nl == std::string::npos) {
                break;
            }
            at = nl + 1;
        }
    }
    std::sort(overlays.begin(), overlays.end());
    result.names = std::move(overlays);
    return result;
}

int workspace_overlay_ls() {
    const NamesResult names = workspace_overlay_names();
    if (names.failure) {
        return report_failure(*names.failure);
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    std::map<std::string, int> counts;
    for (const auto &[id, folder] : folders.folders) {
        (void)id;
        counts[folder.project]++;
    }
    std::fputs("NAME\tATTACHMENTS\n", stdout);
    for (const std::string &name : names.names) {
        std::fprintf(stdout, "%s\t%d\n", name.c_str(), counts[name]);
    }
    return 0;
}

int workspace_overlay_rm(const std::string &name) {
    if (!name_ok(name, 64)) {
        report_workspace_error("workspace: overlay rm: name " + ws::go_quote(name) + " must match " +
                                   std::string(kProjectNameRule),
                               2);
        return 2;
    }
    const NamesResult names = workspace_overlay_names();
    if (names.failure) {
        return report_failure(*names.failure);
    }
    if (std::find(names.names.begin(), names.names.end(), name) == names.names.end()) {
        report_workspace_error("workspace: overlay " + name + " does not exist", 1);
        return 1;
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    std::vector<std::string> refs;
    for (const auto &[id, folder] : folders.folders) {
        if (folder.project != name) {
            continue;
        }
        const std::vector<std::string> containers = workspace_containers_with_folder(id);
        if (!containers.empty()) {
            refs.push_back("folder " + id + " (container " + join_strings(containers, ", ") + ")");
        } else {
            refs.push_back("folder " + id);
        }
    }
    std::sort(refs.begin(), refs.end());
    if (!refs.empty()) {
        report_workspace_error("workspace: overlay " + name + " is still referenced: " + join_strings(refs, "; ") +
                                   "; remove those containers first (workspace rm NAME [--discard])",
                               1);
        return 1;
    }
    const WorkspaceCallResult down = workspace_call({"down", "-project", name, "-purge"});
    if (down.error) {
        return report_failure(
            Failure{"workspace: removing overlay " + name + ": " + down.error->message, down.error->exit_code});
    }
    if (down.code != 0) {
        report_workspace_error("workspace: removing overlay " + name + ": `down -project " + name +
                                   " -purge` failed (exit " + std::to_string(down.code) + "): " +
                                   ws::trim_space(down.out),
                               1);
        return 1;
    }
    const std::string removed = "overlay " + name + " removed: " + ws::trim_space(down.out) + "\n";
    std::fwrite(removed.data(), 1, removed.size(), stdout);
    return 0;
}

// Go's FileMode.Type().String(): the type letters followed by nine dashes for
// the masked permission bits (io/fs/fs.go:215-239).
std::string go_mode_type_string(mode_t mode) {
    std::string letters;
    if (S_ISDIR(mode)) {
        letters += 'd';
    } else if (S_ISLNK(mode)) {
        letters += 'L';
    } else if (S_ISFIFO(mode)) {
        letters += 'p';
    } else if (S_ISSOCK(mode)) {
        letters += 'S';
    } else if (S_ISBLK(mode)) {
        letters += 'D';
    } else if (S_ISCHR(mode)) {
        letters += "Dc";
    } else {
        letters += '?';
    }
    letters += "---------";
    return letters;
}

struct OverlayTarResult {
    bool ok = false;
    int fd = -1;
    std::int64_t length = 0;
    std::string sha256;
    Failure failure;
    OverlayTarResult() = default;
    OverlayTarResult(const OverlayTarResult &) = delete;
    OverlayTarResult &operator=(const OverlayTarResult &) = delete;
    OverlayTarResult(OverlayTarResult &&other) noexcept
        : ok(other.ok), fd(other.fd), length(other.length), sha256(std::move(other.sha256)),
          failure(std::move(other.failure)) {
        other.ok = false;
        other.fd = -1;
    }
    OverlayTarResult &operator=(OverlayTarResult &&other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            ok = other.ok;
            fd = other.fd;
            length = other.length;
            sha256 = std::move(other.sha256);
            failure = std::move(other.failure);
            other.ok = false;
            other.fd = -1;
        }
        return *this;
    }
};
static_assert(!std::is_copy_constructible_v<OverlayTarResult>);
static_assert(!std::is_copy_assignable_v<OverlayTarResult>);
static_assert(std::is_move_constructible_v<OverlayTarResult>);

bool overlay_tar_write(int fd, const std::string &tar_name, std::string_view bytes, ws::Sha256 &digest,
                       Failure &failure) {
    std::size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            failure = Failure{ws::go_path_error("write", tar_name, errno), 1};
            return false;
        }
        if (n == 0) {
            failure = Failure{ws::go_path_error("write", tar_name, EIO), 1};
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    if (!bytes.empty()) {
        ws::sha256_update(digest, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    }
    return true;
}

bool overlay_tar_walk(const std::string &dir, const std::string &rel, int fd, const std::string &tar_name,
                      ws::Sha256 &digest, Failure &failure) {
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        failure = Failure{ws::go_path_error("open", dir, entries.error()), 1};
        return false;
    }
    std::sort(entries->begin(), entries->end(), [](const ovl::sys::stdfs::DirEntry &a,
                                                   const ovl::sys::stdfs::DirEntry &b) {
        return std::lexicographical_compare(
            a.name.begin(), a.name.end(), b.name.begin(), b.name.end(),
            [](unsigned char x, unsigned char y) { return x < y; });
    });
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        const std::string child_rel = rel.empty() ? entry.name : rel + "/" + entry.name;
        if (!entry.metadata) {
            failure = Failure{ws::go_path_error("lstat", entry.path, entry.metadata.error()), 1};
            return false;
        }
        const struct stat &st = *entry.metadata;
        ws::TarWriteEntry item;
        item.name = child_rel;
        item.mtime = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        item.mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
        std::int64_t body_size = 0;
        if (S_ISREG(st.st_mode)) {
            item.typeflag = '0';
            item.mode = static_cast<std::int64_t>(st.st_mode & 0777);
            body_size = static_cast<std::int64_t>(st.st_size);
        } else if (S_ISDIR(st.st_mode)) {
            item.typeflag = '5';
            item.mode = static_cast<std::int64_t>(st.st_mode & 0777);
            item.name = child_rel + "/";
        } else if (S_ISLNK(st.st_mode)) {
            const auto target = ovl::sys::stdfs::read_link(entry.path);
            if (!target) {
                failure = Failure{ws::go_path_error("readlink", entry.path, target.error()), 1};
                return false;
            }
            item.typeflag = '2';
            item.mode = 0777;
            item.linkname = *target;
        } else {
            failure = Failure{"overlay create: " + child_rel + " is a " + go_mode_type_string(st.st_mode) +
                                  "; an overlay base takes regular files, directories and symbolic links",
                              1};
            return false;
        }
        auto headers = ws::tar_entry_headers(item, body_size);
        if (!headers) {
            failure = Failure{headers.error().text.empty() ? headers.error().to_string() : headers.error().text, 1};
            return false;
        }
        if (!overlay_tar_write(fd, tar_name, *headers, digest, failure)) {
            return false;
        }
        if (S_ISREG(st.st_mode)) {
            const int src = ::open(entry.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (src < 0) {
                // Go writes the header first; a walk error after it is joined
                // with tar.Writer.Close's "missed writing N bytes" (~go
                // workspace_overlay.go: errors.Join(walkErr, tw.Close())).
                std::string text = ws::go_path_error("open", entry.path, errno);
                text += "\narchive/tar: missed writing " + std::to_string(body_size) + " bytes";
                failure = Failure{std::move(text), 1};
                return false;
            }
            char buf[65536];
            std::int64_t total = 0;
            for (;;) {
                const ssize_t n = ::read(src, buf, sizeof buf);
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int err = errno;
                    ::close(src);
                    std::string text = ws::go_path_error("read", entry.path, err);
                    if (total < body_size) {
                        text += "\narchive/tar: missed writing " + std::to_string(body_size - total) + " bytes";
                    }
                    failure = Failure{std::move(text), 1};
                    return false;
                }
                if (n == 0) {
                    break;
                }
                total += n;
                if (!overlay_tar_write(fd, tar_name, std::string_view(buf, static_cast<std::size_t>(n)), digest,
                                       failure)) {
                    ::close(src);
                    return false;
                }
            }
            ::close(src);
            if (total < body_size) {
                failure = Failure{"archive/tar: missed writing " + std::to_string(body_size - total) + " bytes", 1};
                return false;
            }
            if (total > body_size) {
                failure = Failure{"archive/tar: write too long", 1};
                return false;
            }
        }
        const std::int64_t rem = body_size % 512;
        if (rem != 0) {
            const std::string padding(static_cast<std::size_t>(512 - rem), '\0');
            if (!overlay_tar_write(fd, tar_name, padding, digest, failure)) {
                return false;
            }
        }
        if (S_ISDIR(st.st_mode)) {
            if (!overlay_tar_walk(entry.path, child_rel, fd, tar_name, digest, failure)) {
                return false;
            }
        }
    }
    return true;
}

// workspaceOverlayTar: the directory's tar written to an unnamed file in
// TMPDIR (O_TMPFILE), hashed and returned at offset 0.
OverlayTarResult workspace_overlay_tar(const std::string &src) {
    OverlayTarResult result;
    const std::string dir = temp_directory();
    const int fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        result.failure = Failure{"client: open an unnamed file in " + dir + " (TMPDIR, O_TMPFILE): " +
                                     ws::go_errno_text(errno),
                                 1};
        return result;
    }
    const std::string tar_name = ws::join_path(dir, "workspace-overlay-tar (unnamed)");
    ws::Sha256 digest;
    Failure failure;
    bool walked = true;
    const auto root = ovl::sys::stdfs::symlink_metadata(src);
    if (!root) {
        failure = Failure{ws::go_path_error("lstat", src, root.error()), 1};
        walked = false;
    } else if (S_ISDIR(root->st_mode)) {
        walked = overlay_tar_walk(src, "", fd, tar_name, digest, failure);
    }
    if (walked) {
        const std::string trailer(1024, '\0');
        walked = overlay_tar_write(fd, tar_name, trailer, digest, failure);
    }
    if (!walked) {
        ::close(fd);
        result.failure = std::move(failure);
        return result;
    }
    if (::fsync(fd) != 0) {
        result.failure = Failure{ws::go_path_error("sync", tar_name, errno), 1};
        ::close(fd);
        return result;
    }
    const off_t length = ::lseek(fd, 0, SEEK_END);
    if (length < 0) {
        result.failure = Failure{ws::go_path_error("seek", tar_name, errno), 1};
        ::close(fd);
        return result;
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        result.failure = Failure{ws::go_path_error("seek", tar_name, errno), 1};
        ::close(fd);
        return result;
    }
    result.ok = true;
    result.fd = fd;
    result.length = static_cast<std::int64_t>(length);
    result.sha256 = ws::sha256_hex(digest);
    return result;
}

std::optional<Failure> client_overlay_up(const std::string &file, int tar_fd, std::int64_t length,
                                         const std::string &sum) {
    const int body = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (body < 0) {
        return Failure{"client: read " + file + ": " + ws::go_path_error("open", file, errno), 1};
    }
    const std::string dir = temp_directory();
    std::string pattern = dir + "/workspace-overlay-reply-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int out = ::mkstemp(name.data());
    if (out < 0) {
        const int err = errno;
        ::close(body);
        return Failure{"open " + pattern + ": " + ws::go_errno_text(err), 1};
    }
    (void)::fcntl(out, F_SETFD, FD_CLOEXEC);
    ::unlink(name.data());
    ws::control::Call request;
    request.argv = {"up", "-kind", "overlay", "-file-fd", "3", "-tar-fd", "4", "-tar-bytes",
                    std::to_string(length), "-tar-sha256", sum};
    request.stdin_fd = body;
    request.stdout_fd = out;
    request.stderr_fd = STDERR_FILENO;
    request.extra_fds.push_back(body);
    request.extra_fds.push_back(tar_fd);
    request.cancelled = &control_call_cancelled;
    const ws::control::Outcome outcome = ws::control::call(request);
    ::close(body);
    if (outcome.usage) {
        ::close(out);
        return Failure{"workspace: overlay create: " + outcome.error, 2};
    }
    if (!outcome.replied) {
        ::close(out);
        return Failure{"workspace: overlay create: " + outcome.error, 1};
    }
    if (::lseek(out, 0, SEEK_SET) >= 0) {
        const std::string data = read_fd_all(out);
        if (!data.empty()) {
            std::fwrite(data.data(), 1, data.size(), stdout);
        }
    }
    ::close(out);
    if (outcome.exit_code != 0) {
        return Failure{"workspace: overlay create failed (exit " + std::to_string(outcome.exit_code) + ")", 1};
    }
    return std::nullopt;
}

int workspace_overlay_create(const std::vector<std::string> &args) {
    std::string git_root = ws::sysx::get_env("WORKSPACE_GIT_ROOT");
    std::vector<std::string> rest;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--git-root") {
            if (i + 1 == args.size()) {
                report_workspace_error("workspace: --git-root takes a directory", 2);
                return 2;
            }
            git_root = args[++i];
        } else if (arg.starts_with("--git-root=")) {
            git_root = arg.substr(std::string("--git-root=").size());
        } else {
            rest.push_back(arg);
        }
    }
    if (rest.size() != 2) {
        report_workspace_error("workspace: overlay create takes NAME DIRECTORY", 2);
        return 2;
    }
    const std::string name = rest[0];
    const std::string dir = rest[1];
    if (!name_ok(name, 48)) {
        report_workspace_error("workspace: overlay name " + ws::go_quote(name) + " must match " +
                                   std::string(kProjectNameRule),
                               2);
        return 2;
    }
    if (git_root.empty()) {
        report_workspace_error("workspace: overlay create needs the git root (--git-root or WORKSPACE_GIT_ROOT): "
                               "the directory under the service's project_paths where the base's build path is made",
                               2);
        return 2;
    }
    std::string src;
    if (!go_abs(dir, src)) {
        report_workspace_error("workspace: overlay create: " + dir + ": getwd: " + ws::go_errno_text(errno), 2);
        return 2;
    }
    struct stat st {};
    if (::stat(src.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        report_workspace_error("workspace: overlay create: " + src + " is not a directory", 2);
        return 2;
    }
    std::string runtime_error;
    const std::string runtime = workspace_runtime_dir(&runtime_error);
    if (!runtime_error.empty()) {
        report_workspace_error(runtime_error, 1);
        return 1;
    }
    const std::string file = ws::join_path(runtime, "overlay-" + name + "-" + std::to_string(::getpid()) + ".yml");
    const std::string body =
        "version: 1\nproject: " + name + "\npath: " + trim_right_slashes(git_root) + "/" + name + "\n";
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        report_workspace_error("overlay create: write " + file + ": " + ws::go_path_error("open", file, errno), 1);
        return 1;
    }
    const ssize_t wrote = ::write(fd, body.data(), body.size());
    const int write_err = wrote == static_cast<ssize_t>(body.size()) ? 0 : (wrote < 0 ? errno : EIO);
    ::close(fd);
    if (write_err != 0) {
        report_workspace_error("overlay create: write " + file + ": " +
                                   ws::go_path_error("write", file, write_err),
                               1);
        return 1;
    }
    OverlayTarResult tar = workspace_overlay_tar(src);
    if (!tar.ok) {
        (void)::unlink(file.c_str());
        return report_failure(tar.failure);
    }
    const std::optional<Failure> failure = client_overlay_up(file, tar.fd, tar.length, tar.sha256);
    ::close(tar.fd);
    (void)::unlink(file.c_str());
    if (failure) {
        return report_failure(*failure);
    }
    return 0;
}

int workspace_overlay_command(const std::vector<std::string> &full_args) {
    if (full_args.empty() || full_args[0] != "overlay") {
        report_workspace_error("unknown workspace command " + ws::go_quote(full_args.empty() ? "" : full_args[0]), 2);
        return 2;
    }
    const std::vector<std::string> rest(full_args.begin() + 1, full_args.end());
    if (rest.size() == 1 && rest[0] == "ls") {
        return workspace_overlay_ls();
    }
    if (rest.size() == 2 && rest[0] == "rm") {
        return workspace_overlay_rm(rest[1]);
    }
    if (rest.size() >= 1 && rest[0] == "create") {
        return workspace_overlay_create(std::vector<std::string>(rest.begin() + 1, rest.end()));
    }
    report_workspace_error("workspace: overlay takes create NAME DIRECTORY, ls, or rm NAME", 2);
    return 2;
}

// workspaceUserTool (workspace_unit.go): systemctl runs for the caller with
// scrubEnv(os.Environ()), filling a missing XDG_RUNTIME_DIR or bus address in
// from the uid's runtime directory.
std::vector<std::string> workspace_user_tool_env() {
    std::vector<std::string> env;
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        env.emplace_back(*entry);
    }
    env = ws::scrub_env(env);
    const std::string run = "/run/user/" + std::to_string(::getuid());
    const auto set_default = [&](const std::string &key, const std::string &value) {
        if (!ws::sysx::get_env(key).empty()) {
            return;
        }
        const std::string prefix = key + "=";
        for (std::string &entry : env) {
            if (entry.compare(0, prefix.size(), prefix) == 0) {
                entry = prefix + value;
                return;
            }
        }
        env.push_back(prefix + value);
    };
    set_default("XDG_RUNTIME_DIR", run);
    set_default("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + run + "/bus");
    return env;
}

struct SystemctlResult {
    std::string out;
    int code = -1;
    std::string error;
};

// workspaceSystemctl (workspace_unit.go): systemctl --user ARGS for the caller
// with its combined stdout and stderr, the exit status; error is set only when
// systemctl could not be started.
SystemctlResult workspace_systemctl(const std::vector<std::string> &args) {
    SystemctlResult result;
    std::vector<std::string> full{"--user"};
    full.insert(full.end(), args.begin(), args.end());
    auto spawned = ws::sysx::spawn_piped_session_env("systemctl", full, workspace_user_tool_env(), "/", true);
    if (!spawned) {
        if (command_cancel_requested()) {
            result.code = -1;
            result.error = "context canceled";
            return result;
        }
        const int err = spawned.error();
        if (err == ENOENT) {
            result.error = "exec: \"systemctl\": executable file not found in $PATH";
        } else {
            result.error = "fork/exec systemctl: " + ws::go_errno_text(err);
        }
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    // Go's workspaceUserTool runs the child with sessionCommand (no context
    // kill) and checks ctx.Err() only after CombinedOutput returns
    // (workspace_unit.go:89-95): systemctl runs to completion and a cancelled
    // context is reported as code -1, "context canceled" after it exits.
    child.stdin_write.reset();
    const int out_fd = child.stdout_read.as_raw_fd();
    std::string out;
    char buffer[4096];
    for (;;) {
        pollfd fd{out_fd, POLLIN, 0};
        const int ready = ::poll(&fd, 1, 20);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            continue;
        }
        const ssize_t n = ::read(out_fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        out.append(buffer, static_cast<std::size_t>(n));
    }
    child.stdout_read.reset();
    const auto waited = ovl::sys::wait(child.pid);
    result.out = std::move(out);
    if (command_cancel_requested()) {
        result.code = -1;
        result.error = "context canceled";
        return result;
    }
    result.code = waited ? *waited : -1;
    return result;
}

struct UnitShowResult {
    std::map<std::string, std::string> fields;
    std::string error;
};

// workspaceUnitShow (workspace_unit.go): systemctl --user show, its stdout and
// stderr combined, fields from "key=value" lines.
UnitShowResult workspace_unit_show(const std::string &unit) {
    UnitShowResult result;
    const SystemctlResult call = workspace_systemctl(
        {"show", "-p", "ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState", unit});
    if (!call.error.empty()) {
        result.error = call.error;
        return result;
    }
    const std::string &out = call.out;
    for (std::size_t at = 0; at <= out.size();) {
        const std::size_t nl = out.find('\n', at);
        const std::string_view line(out.data() + at, (nl == std::string::npos ? out.size() : nl) - at);
        const std::size_t eq = line.find('=');
        if (eq != std::string_view::npos) {
            result.fields[std::string(line.substr(0, eq))] = std::string(line.substr(eq + 1));
        }
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = result.fields.find(key);
        return it == result.fields.end() ? std::string() : it->second;
    };
    if (call.code != 0 && field("LoadState") != "not-found") {
        result.error = "workspace: cannot inspect unit " + unit + ": systemctl exited " + std::to_string(call.code) +
                       ": " + ws::trim_space(out);
        return result;
    }
    if (field("LoadState") != "not-found" && field("ActiveState").empty()) {
        result.error = "workspace: cannot inspect unit " + unit + ": systemctl returned no ActiveState";
        return result;
    }
    return result;
}

// The same write as io.Copy to os.Stdout: every byte, EINTR retried.
int write_stdout_all(std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(STDOUT_FILENO, bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return 0;
}

// workspaceStateDir for the local container commands: the record directory
// $XDG_STATE_HOME/overlayfs-pipeline/workspaces, made 0700, with the PathError
// text Go's os.MkdirAll returns when a component blocks it.
struct StateDirResult {
    std::string dir;
    std::string error;
};

StateDirResult workspace_command_state_dir() {
    StateDirResult result;
    auto home = ws::workspace_state_home();
    if (!home) {
        result.error = home.error().text.empty() ? home.error().to_string() : home.error().text;
        return result;
    }
    result.dir = ws::join_path(ws::join_path(*home, "overlayfs-pipeline"), "workspaces");
    result.error = go_mkdir_all_0700(result.dir);
    return result;
}

// A record read failure as workspace logs/ps/down report it: the load's own
// sentence, or the os.ReadFile PathError when the errno had none.
std::string workspace_record_read_error(std::string_view name, const std::string &state_dir,
                                        const ws::IoError &err) {
    if (!err.text.empty()) {
        return err.text;
    }
    const std::string record_path = ws::join_path(state_dir, std::string(name) + ".json");
    return ws::go_path_error(err.errno_value == EISDIR ? "read" : "open", record_path, err.errno_value);
}

// `workspace ps` (workspace.go): the record files in the state directory,
// sorted, with the unit's state from systemctl (`down` unless loaded).
int workspace_ps_command(const std::vector<std::string> &args) {
    if (!args.empty()) {
        report_workspace_error("unexpected argument " + ws::go_quote(args[0]), 2);
        return 2;
    }
    const StateDirResult state = workspace_command_state_dir();
    if (!state.error.empty()) {
        report_workspace_error(state.error, 1);
        return 1;
    }
    auto entries = ovl::sys::stdfs::read_dir(state.dir);
    if (!entries) {
        report_workspace_error(ws::go_path_error("open", state.dir, entries.error()), 1);
        return 1;
    }
    std::vector<std::string> names;
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        const std::string &filename = entry.name;
        if (filename.size() >= 5 && filename.compare(filename.size() - 5, 5, ".json") == 0) {
            names.push_back(filename.substr(0, filename.size() - 5));
        }
    }
    std::sort(names.begin(), names.end());
    std::string out = "NAME\tSTATE\tGITS\tCACHES\n";
    for (const std::string &name : names) {
        const auto loaded = ws::load_workspace_record(name);
        if (!loaded) {
            report_workspace_error(workspace_record_read_error(name, state.dir, loaded.error()), 1);
            return 1;
        }
        if (!loaded->has_value()) {
            // Go's workspacePs dereferences the nil record here and panics
            // (tests/GO-DEFECTS.md). R22: refuse with Go's panic exit code and
            // a short factual message naming the missing record.
            report_workspace_error("workspace: container " + name + ": record is missing", 2);
            return 2;
        }
        const ws::WorkspaceRecord &rec = loaded->value();
        const UnitShowResult show = workspace_unit_show(rec.unit);
        if (!show.error.empty()) {
            return report_failure(Failure{show.error, 1});
        }
        const auto field = [&](const std::string &key) -> std::string {
            const auto it = show.fields.find(key);
            return it == show.fields.end() ? std::string() : it->second;
        };
        std::string state_value = "down";
        if (field("LoadState") == "loaded") {
            state_value = field("ActiveState");
        }
        std::vector<std::string> gits;
        for (const ws::WorkspaceAttachment &a : rec.attachments) {
            gits.push_back(a.base_name() + ":" + a.target + "=" + a.folder);
        }
        std::vector<std::string> caches;
        for (const ws::WorkspaceCache &c : rec.caches) {
            caches.push_back(c.cache + ":" + c.target);
        }
        if (caches.empty()) {
            caches.push_back("-");
        }
        out += rec.name + "\t" + state_value + "\t" + join_strings(gits, ",") + "\t" + join_strings(caches, ",") + "\n";
    }
    const int write_error = write_stdout_all(out);
    if (write_error != 0) {
        report_workspace_error(ws::go_path_error("write", "/dev/stdout", write_error), 1);
        return 1;
    }
    return 0;
}

// workspaceStopUnit (workspace_unit.go): systemctl --user stop UNIT, then the
// unit's state; a stop is confirmed when the unit is gone or inactive/failed
// with no main pid, else the caller is told what systemd answered.
struct StopUnitResult {
    UnitShowResult show;
    std::string error;
};

StopUnitResult workspace_stop_unit(const std::string &unit) {
    StopUnitResult result;
    const SystemctlResult stop = workspace_systemctl({"stop", unit});
    result.show = workspace_unit_show(unit);
    if (!result.show.error.empty()) {
        result.error = result.show.error;
        return result;
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = result.show.fields.find(key);
        return it == result.show.fields.end() ? std::string() : it->second;
    };
    const std::string state = field("ActiveState");
    if (field("LoadState") == "not-found" ||
        ((state == "inactive" || state == "failed") && field("MainPID") == "0")) {
        return result;
    }
    result.error = "workspace: cannot confirm unit " + unit + " stopped (state " + state + ", pid " +
                   field("MainPID") + ", stop exit " + std::to_string(stop.code) + ": " + ws::trim_space(stop.out) +
                   "): " + (stop.error.empty() ? "<nil>" : stop.error);
    return result;
}

// `workspace down NAME` (workspace.go): under the container's lock, stop its
// unit and drop the leases still held on its folders; the uppers are kept.
int workspace_down_command(const std::vector<std::string> &args) {
    if (args.empty()) {
        report_workspace_error("missing argument 2 (see the usage)", 2);
        return 2;
    }
    const std::string &name = args[0];
    if (args.size() > 1) {
        report_workspace_error("unexpected argument " + ws::go_quote(args[1]), 2);
        return 2;
    }
    const StateDirResult state = workspace_command_state_dir();
    if (!state.error.empty()) {
        report_workspace_error(state.error, 1);
        return 1;
    }
    const std::string lock_path = ws::join_path(state.dir, name + ".lock");
    const int lock_fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        const int err = errno;
        report_workspace_error(ws::go_path_error("open", lock_path, err), 1);
        return 1;
    }
    struct LockCloser {
        int fd = -1;
        explicit LockCloser(int raw) : fd(raw) {}
        LockCloser(const LockCloser &) = delete;
        LockCloser &operator=(const LockCloser &) = delete;
        LockCloser(LockCloser &&other) noexcept : fd(other.fd) { other.fd = -1; }
        LockCloser &operator=(LockCloser &&other) noexcept {
            if (this != &other) {
                if (fd >= 0) {
                    ::close(fd);
                }
                fd = other.fd;
                other.fd = -1;
            }
            return *this;
        }
        ~LockCloser() {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };
    static_assert(!std::is_copy_constructible_v<LockCloser>);
    static_assert(std::is_move_constructible_v<LockCloser>);
    LockCloser lock{lock_fd};
    if (::flock(lock.fd, LOCK_EX | LOCK_NB) != 0) {
        report_workspace_error("workspace: container " + name + ": another workspace up/down holds its lock", 1);
        return 1;
    }
    const auto loaded = ws::load_workspace_record(name);
    if (!loaded) {
        report_workspace_error(workspace_record_read_error(name, state.dir, loaded.error()), 1);
        return 1;
    }
    if (!loaded->has_value()) {
        report_workspace_error("workspace: container " + name + " does not exist", 1);
        return 1;
    }
    const ws::WorkspaceRecord &rec = loaded->value();
    const StopUnitResult stopped = workspace_stop_unit(rec.unit);
    if (!stopped.error.empty()) {
        return report_failure(Failure{stopped.error, 1});
    }
    // A unit that failed stays failed: reset it so the next up starts clean.
    (void)workspace_systemctl({"reset-failed", rec.unit});
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        const auto found = folders.folders.find(attachment.folder);
        if (found != folders.folders.end() && found->second.has_lease) {
            // workspaceUnleaseFree: a refusal is ignored (the service refuses
            // to drop a live lease of another pid).
            (void)workspace_call({"folder", "-op", "unlease", "-id", attachment.folder,
                                  "-pid", std::to_string(::getpid())});
        }
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = stopped.show.fields.find(key);
        return it == stopped.show.fields.end() ? std::string() : it->second;
    };
    std::string active = field("ActiveState");
    if (active.empty()) {
        active = "gone";
    }
    std::vector<std::string> uppers;
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        uppers.push_back(attachment.folder);
    }
    const std::string line = "container " + name + " is down (unit " + rec.unit + " " + active + "); uppers kept: " +
                             join_strings(uppers, " ") + "\n";
    (void)write_stdout_all(line);
    return 0;
}

// `workspace logs NAME` (workspace_logs.go): the container unit's own log file
// <runtime>/NAME.log, then the exit result systemd recorded for its unit.
int workspace_logs_command(const std::vector<std::string> &args) {
    if (args.size() != 1 || (!args.empty() && args[0].starts_with('-'))) {
        report_workspace_error("workspace logs takes one container name", 2);
        return 2;
    }
    const std::string &name = args[0];
    if (!name_ok(name, 48)) {
        report_workspace_error("container name " + ws::go_quote(name) +
                                   " must match ^[a-z0-9][a-z0-9-]{0,47}$",
                               2);
        return 2;
    }
    auto home = ws::workspace_state_home();
    if (!home) {
        report_workspace_error(home.error().text.empty() ? home.error().to_string() : home.error().text, 1);
        return 1;
    }
    const std::string state_dir = ws::join_path(ws::join_path(*home, "overlayfs-pipeline"), "workspaces");
    const std::string state_error = go_mkdir_all_0700(state_dir);
    if (!state_error.empty()) {
        report_workspace_error(state_error, 1);
        return 1;
    }
    const auto loaded = ws::load_workspace_record(name);
    if (!loaded) {
        const ws::IoError &err = loaded.error();
        std::string text = err.text;
        if (text.empty()) {
            const std::string record_path = ws::join_path(state_dir, name + ".json");
            text = ws::go_path_error(err.errno_value == EISDIR ? "read" : "open", record_path, err.errno_value);
        }
        report_workspace_error(text, 1);
        return 1;
    }
    if (!loaded->has_value()) {
        report_workspace_error("workspace: container " + name + " does not exist", 1);
        return 1;
    }
    const ws::WorkspaceRecord &rec = loaded->value();
    if (rec.uid != static_cast<int64_t>(::getuid())) {
        report_workspace_error("workspace: container " + name + " belongs to uid " + std::to_string(rec.uid) +
                                   ", not to the caller (uid " + std::to_string(::getuid()) + ")",
                               1);
        return 1;
    }
    std::string runtime_error;
    const std::string runtime = workspace_runtime_dir(&runtime_error);
    if (!runtime_error.empty()) {
        report_workspace_error(runtime_error, 1);
        return 1;
    }
    const std::string path = ws::join_path(runtime, name + ".log");
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buffer[65536];
        for (;;) {
            const ssize_t n = ::read(fd, buffer, sizeof buffer);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                ::close(fd);
                // Go's io.Copy on Linux uses copy_file_range into /dev/stdout,
                // so a read error (a directory opened as a file) surfaces on
                // the write side with that call's name (review probe
                // log-is-dir: "write /dev/stdout: copy_file_range: is a
                // directory").
                report_workspace_error("workspace: container " + name + ": reading " + path + ": write /dev/stdout: "
                                           "copy_file_range: " +
                                           ws::go_errno_text(err),
                                       1);
                return 1;
            }
            if (n == 0) {
                break;
            }
            const int write_error = write_stdout_all(std::string_view(buffer, static_cast<std::size_t>(n)));
            if (write_error != 0) {
                ::close(fd);
                report_workspace_error("workspace: container " + name + ": reading " + path + ": " +
                                           ws::go_path_error("write", "/dev/stdout", write_error),
                                       1);
                return 1;
            }
        }
        ::close(fd);
    } else if (errno == ENOENT) {
        const std::string line = "unit " + rec.unit + ": no output recorded (" + path + " does not exist yet)\n";
        (void)write_stdout_all(line);
    } else {
        const int err = errno;
        report_workspace_error("workspace: container " + name + ": reading " + path + ": " +
                                   ws::go_path_error("open", path, err),
                               1);
        return 1;
    }
    const UnitShowResult show = workspace_unit_show(rec.unit);
    if (!show.error.empty()) {
        return report_failure(Failure{show.error, 1});
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = show.fields.find(key);
        return it == show.fields.end() ? std::string() : it->second;
    };
    if (field("LoadState") == "not-found") {
        const std::string line =
            "unit " + rec.unit + ": not known to systemd (never started under this name, or reset since)\n";
        (void)write_stdout_all(line);
        return 0;
    }
    const std::string state = field("ActiveState").empty() ? "unknown" : field("ActiveState");
    const std::string result = field("Result").empty() ? "unknown" : field("Result");
    const std::string status = field("ExecMainStatus").empty() ? "unknown" : field("ExecMainStatus");
    const std::string line = "exit: result=" + result + " status=" + status + " state=" + state + "\n";
    (void)write_stdout_all(line);
    return 0;
}

// workspaceFolderRetained (workspace_rm.go): names what releasing the folder
// would delete: of an overlay folder what the service found in its upper, of a
// git folder from its last shadow, or "" when that proves it clean.
// A folder with no shadow cannot be proven clean, so it counts as retained
// work.
std::string workspace_folder_retained(const FolderView *folder) {
    if (folder == nullptr) {
        return {};
    }
    if (folder->changes) {
        const FolderChanges &c = *folder->changes;
        if (!c.error.empty()) {
            return "what it holds cannot be read: " + c.error;
        }
        return c.clean ? std::string() : "changes in its upper: " + join_strings(c.paths, ", ");
    }
    if (!folder->has_shadow) {
        return "no shadow records its state, so it cannot be proven clean";
    }
    const auto first_n = [](const std::vector<std::string> &items, std::size_t n) {
        if (items.size() <= n) {
            return items;
        }
        return std::vector<std::string>(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(n));
    };
    std::vector<std::string> why;
    if (!folder->shadow.clean) {
        why.push_back("uncommitted changes since the shadow (index or working tree differ from HEAD, untracked files included)");
    }
    if (!folder->shadow.git_work.empty()) {
        why.push_back("git state that is work: " + join_strings(first_n(folder->shadow.git_work, 5), "; "));
    }
    if (!folder->shadow.ignored_work.empty()) {
        why.push_back("ignored files that count as work: " + join_strings(first_n(folder->shadow.ignored_work, 5), ", "));
    }
    return join_strings(why, "; ");
}

// workspaceReleaseFolder (workspace_rm.go): `folder -op release -id FOLDER`
// through the daemon; the service removes the mount, the upper and the folder
// record, keeping the git base. `folder release` prints one plain line, not
// JSON, so the exit status is the answer.
std::optional<Failure> workspace_release_folder(const std::string &folder) {
    const WorkspaceCallResult call = workspace_call({"folder", "-op", "release", "-id", folder});
    if (call.error) {
        return Failure{"folder release " + folder + ": " + call.error->message, call.error->exit_code};
    }
    if (call.code != 0) {
        return Failure{"folder release " + folder + " failed (exit " + std::to_string(call.code) + "): " +
                           ws::trim_space(call.out),
                       1};
    }
    return std::nullopt;
}

std::string dashes(const std::vector<std::string> &items) {
    return items.empty() ? "-" : join_strings(items, " ");
}

bool workspace_unit_active(const std::string &state) {
    return state == "active" || state == "activating" || state == "deactivating" || state == "reloading";
}

// workspaceRm (workspace_rm.go): remove a stopped container NAME: its record,
// its attachment records and its folders' leases; the folders go with it, the
// git bases stay.
int workspace_rm(const std::string &name, bool discard) {
    if (!name_ok(name, 48)) {
        report_workspace_error("container name " + ws::go_quote(name) + " must match ^[a-z0-9][a-z0-9-]{0,47}$", 2);
        return 2;
    }
    // lockWorkspace (workspace.go): the state directory, then the container's
    // lock file, held for the whole command.
    auto home = ws::workspace_state_home();
    if (!home) {
        const ws::IoError &err = home.error();
        report_workspace_error(err.text.empty() ? err.to_string() : err.text, 1);
        return 1;
    }
    const std::string state_dir = ws::join_path(ws::join_path(*home, "overlayfs-pipeline"), "workspaces");
    const std::string state_error = go_mkdir_all_0700(state_dir);
    if (!state_error.empty()) {
        report_workspace_error(state_error, 1);
        return 1;
    }
    const std::string lock_path = ws::join_path(state_dir, name + ".lock");
    const int lock_fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        report_workspace_error(ws::go_path_error("open", lock_path, errno), 1);
        return 1;
    }
    struct LockGuard {
        int fd = -1;
        explicit LockGuard(int raw) : fd(raw) {}
        LockGuard(const LockGuard &) = delete;
        LockGuard &operator=(const LockGuard &) = delete;
        LockGuard(LockGuard &&other) noexcept : fd(other.fd) { other.fd = -1; }
        LockGuard &operator=(LockGuard &&other) noexcept {
            if (this != &other) {
                if (fd >= 0) {
                    ::close(fd);
                }
                fd = other.fd;
                other.fd = -1;
            }
            return *this;
        }
        ~LockGuard() {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };
    static_assert(!std::is_copy_constructible_v<LockGuard>);
    static_assert(std::is_move_constructible_v<LockGuard>);
    LockGuard lock_guard{lock_fd};
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        report_workspace_error("workspace: container " + name + ": another workspace up/down holds its lock", 1);
        return 1;
    }
    const auto loaded = ws::load_workspace_record(name);
    if (!loaded) {
        const ws::IoError &err = loaded.error();
        std::string text = err.text;
        if (text.empty()) {
            const std::string record_path = ws::join_path(state_dir, name + ".json");
            text = ws::go_path_error(err.errno_value == EISDIR ? "read" : "open", record_path, err.errno_value);
        }
        report_workspace_error(text, 1);
        return 1;
    }
    if (!loaded->has_value()) {
        report_workspace_error("workspace: container " + name + " does not exist", 1);
        return 1;
    }
    const ws::WorkspaceRecord &rec = loaded->value();
    if (rec.uid != static_cast<int64_t>(::getuid())) {
        report_workspace_error("workspace: container " + name + " belongs to uid " + std::to_string(rec.uid) +
                                   ", not to the caller (uid " + std::to_string(::getuid()) + ")",
                               1);
        return 1;
    }
    const UnitShowResult show = workspace_unit_show(rec.unit);
    if (!show.error.empty()) {
        return report_failure(Failure{show.error, 1});
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = show.fields.find(key);
        return it == show.fields.end() ? std::string() : it->second;
    };
    const std::string active_state = field("ActiveState");
    if (workspace_unit_active(active_state)) {
        report_workspace_error("workspace: container " + name + " is running (unit " + rec.unit + ", " + active_state +
                                   "): stop it with `workspace down " + name + "` before rm",
                               1);
        return 1;
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return report_failure(*folders.failure);
    }
    const auto folder_of = [&](const std::string &id) -> const FolderView * {
        const auto it = folders.folders.find(id);
        return it == folders.folders.end() ? nullptr : &it->second;
    };
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        const FolderView *folder = folder_of(attachment.folder);
        if (folder != nullptr && folder->has_lease && folder->lease.live) {
            report_workspace_error("workspace: container " + name + ": folder " + attachment.folder +
                                       " is leased by pid " + std::to_string(folder->lease.pid) +
                                       ": stop that process before rm",
                                   1);
            return 1;
        }
    }
    if (!discard) {
        std::vector<std::string> refused;
        for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
            const std::string why = workspace_folder_retained(folder_of(attachment.folder));
            if (!why.empty()) {
                refused.push_back("folder " + attachment.folder + ": " + why);
            }
        }
        if (!refused.empty()) {
            report_workspace_error("workspace: container " + name +
                                       ": retained changes would be deleted by removing it: " +
                                       join_strings(refused, "; ") + "; pass --discard to delete them",
                                   1);
            return 1;
        }
    }
    // A unit that failed stays failed and would keep the name occupied.
    (void)workspace_systemctl({"reset-failed", rec.unit});
    std::vector<std::string> released;
    std::vector<std::string> gits;
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        gits.push_back(attachment.git);
        if (folder_of(attachment.folder) == nullptr) {
            continue; // the folder is gone already: nothing of it to release
        }
        const std::optional<Failure> failure = workspace_release_folder(attachment.folder);
        if (failure) {
            return report_failure(Failure{"workspace: container " + name + ": " + failure->message, failure->exit_code});
        }
        released.push_back(attachment.folder);
    }
    const auto record_path = ws::workspace_record_path(name);
    if (!record_path) {
        const ws::IoError &err = record_path.error();
        report_workspace_error(err.text.empty() ? err.to_string() : err.text, 1);
        return 1;
    }
    if (::unlink(record_path->c_str()) != 0 && errno != ENOENT) {
        const int err = errno;
        report_workspace_error("workspace: container " + name + ": removing " + *record_path + ": " +
                                   ws::go_path_error("remove", *record_path, err),
                               1);
        return 1;
    }
    const std::string line = "container " + name + " removed (unit " + rec.unit + "); gits kept: " + dashes(gits) +
                             "; folders deleted: " + dashes(released) + "\n";
    std::fwrite(line.data(), 1, line.size(), stdout);
    return 0;
}

// workspaceRmArgs (workspace_rm.go): `rm NAME [--discard]`; the flag may stand
// anywhere.
int workspace_rm_command(const std::vector<std::string> &args) {
    bool discard = false;
    std::vector<std::string> names;
    for (const std::string &arg : args) {
        if (arg == "--discard" || arg == "-discard") {
            discard = true;
        } else if (!arg.empty() && arg[0] == '-') {
            report_workspace_error("unknown flag " + ws::go_quote(arg), 2);
            return 2;
        } else {
            names.push_back(arg);
        }
    }
    if (names.size() != 1) {
        report_workspace_error("workspace rm takes one container name and [--discard]", 2);
        return 2;
    }
    return workspace_rm(names[0], discard);
}

// Go's flag.FlagSet.Parse writes the failure itself (the error line, or only
// the defaults for ErrHelp) before the caller's usageError is logged.
std::string flag_failure_output(const ws::goflag::FlagSet &flags) {
    return flags.help() ? flags.PrintDefaults() : flags.error() + "\n" + flags.PrintDefaults();
}

// `workspace agent OP ...` (workspace_command.go:79-83): the folder's agent
// channel, not the control socket. agentClient's own work is ws::agent::run;
// the flag set and the workspace program's error record stay here.
int workspace_agent_command(const std::vector<std::string> &args) {
    ws::goflag::FlagSet flags("agent", ws::goflag::ErrorHandling::ContinueOnError);
    if (!flags.Parse(args)) {
        const std::string text = flag_failure_output(flags);
        std::fwrite(text.data(), 1, text.size(), stderr);
        report_workspace_error(flags.error(), 2, "agent");
        return 2;
    }
    const ws::agent::Outcome outcome =
        ws::agent::run(ws::control::Program::Workspace, flags.args(), &control_call_cancelled);
    if (!outcome.error.empty()) {
        report_workspace_error(outcome.error, outcome.exit_code, "agent");
    }
    return outcome.exit_code;
}

// ------------------------------------------------------------------ run-container
//
// `workspace run-container --up-pid PID [--bwrap BIN] NAME` (the hidden
// command that is the container unit's ExecStart, internal/engine/
// workspace_bridge.go:36-440): the bridge holds the container's folders on
// its own pid, writes the run document the record and the folders describe,
// launches bwrap with that document, reports READY and waits for the sandbox.
// Part 1 of tests/WSCRC-PLAN.md: the flags and usage, bwrap resolution, the
// record and handshake, the leases, the document for a simple record, the
// markers and the bwrap launch. The cache socket binds are a later step of
// that plan.

struct BridgeResult {
    bool error = false;
    std::string message;
    int exit = 0;
};

BridgeResult bridge_error(std::string message) {
    BridgeResult result;
    result.error = true;
    result.message = std::move(message);
    return result;
}

// Go's Main runs the bridge under signal.NotifyContext(SIGINT, SIGTERM)
// (main.go:113): a stop signal before the sandbox hands the bridge ctx.Err()
// ("context canceled"), which main reports as the level=INFO "cancelled" line
// (main.go:128-132). Before bwrap runs, SIGINT is therefore NOT ignored; inside
// workspaceRunSandbox SIGINT becomes ignored and SIGTERM/SIGHUP are forwarded
// to the child (workspace_bridge.go:391-395). The stop signal is handled once
// for the whole program by client_cancel_handler (main.go:113).

BridgeResult bridge_cancelled() {
    return bridge_error("context canceled");
}

BridgeResult bridge_exit(int code) {
    BridgeResult result;
    result.exit = code;
    return result;
}

struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int value) : fd(value) {}
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ~ScopedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

// workspaceBwrapBin (workspace_up.go:59-83): the flag, then $BWRAP_BIN, then
// the release's bin/bwrap beside this executable when it is executable and not
// a directory, then PATH.
std::string workspace_bwrap_bin(const std::string &flag_value) {
    if (!flag_value.empty()) {
        return flag_value;
    }
    const std::string configured = ws::sysx::get_env("BWRAP_BIN");
    if (!configured.empty()) {
        return configured;
    }
    char buffer[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (n > 0) {
        const std::string self(buffer, static_cast<std::size_t>(n));
        const std::size_t slash = self.rfind('/');
        const std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : self.substr(0, slash));
        const std::string bin = ws::clean_path(ws::join_path(ws::clean_path(ws::join_path(dir, "bin")), "bwrap"));
        struct stat st {};
        if (::stat(bin.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && (st.st_mode & 0111) != 0) {
            return bin;
        }
    }
    return "bwrap";
}

// workspaceWaitGo (workspace_bridge.go:107-150): the fifo <runtime>/NAME.go is
// read until its text starts with "go\n"; the up pid is watched through a
// pidfd and its exit is a refusal.
BridgeResult workspace_wait_go(const std::string &name, int64_t up_pid) {
    std::string mkdir_error;
    const std::string dir = workspace_runtime_dir(&mkdir_error);
    if (!mkdir_error.empty()) {
        return bridge_error(mkdir_error);
    }
    const std::string fifo = ws::clean_path(ws::join_path(dir, name + ".go"));
    ScopedFd go_fd(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (go_fd.fd < 0) {
        return bridge_error("workspace: bridge " + name + ": the handshake fifo " + fifo + ": " +
                            ws::go_errno_text(errno));
    }
    ScopedFd pid_fd(static_cast<int>(::syscall(SYS_pidfd_open, static_cast<pid_t>(up_pid), 0)));
    if (pid_fd.fd < 0) {
        return bridge_error("workspace: bridge " + name + ": workspace up (pid " + std::to_string(up_pid) +
                            ") is gone before the start");
    }
    std::string seen;
    char buffer[16];
    for (;;) {
        if (client_cancel_requested != 0) {
            return bridge_cancelled();
        }
        pollfd fds[2];
        fds[0] = {go_fd.fd, POLLIN, 0};
        fds[1] = {pid_fd.fd, POLLIN, 0};
        const int rc = ::poll(fds, 2, 1000);
        if (rc < 0 && errno != EINTR) {
            return bridge_error("workspace: bridge " + name + ": waiting for the start: " + ws::go_errno_text(errno));
        }
        if (fds[1].revents != 0) {
            return bridge_error("workspace: bridge " + name + ": workspace up (pid " + std::to_string(up_pid) +
                                ") exited before it released the start");
        }
        if ((fds[0].revents & POLLIN) != 0) {
            const ssize_t n = ::read(go_fd.fd, buffer, sizeof buffer);
            if (n > 0) {
                seen.append(buffer, static_cast<std::size_t>(n));
                if (seen.rfind("go\n", 0) == 0) {
                    return {};
                }
            } else if (n < 0 && errno != EAGAIN) {
                return bridge_error("workspace: bridge " + name + ": the handshake fifo: " + ws::go_errno_text(errno));
            }
        }
    }
}

// workspaceLeaseNow (workspace_bridge.go:201-215): lease FOLDER on this pid and
// return the lease's idle_seconds.
BridgeResult workspace_lease_now(const std::string &folder, const std::string &label, double &idle_out) {
    const ServiceResult service =
        workspace_service({"lease", "-id", folder, "-pid", std::to_string(::getpid()), "-label", label, "-json"});
    if (service.failure) {
        return bridge_error("workspace: folder " + folder + ": lease refused: " + service.failure->message);
    }
    const auto parsed = ws::json::parse(service.raw);
    if (!parsed) {
        return bridge_error("workspace: folder " + folder + ": the lease reply: " + parsed.error());
    }
    idle_out = 0;
    if (!parsed->is_object()) {
        return bridge_error(
            "workspace: folder " + folder + ": the lease reply: json: cannot unmarshal " + json_unmarshal_kind(*parsed) +
            " into Go value of type struct { Lease struct { Idle float64 \"json:\\\"idle_seconds\\\"\" } "
            "\"json:\\\"lease\\\"\" }");
    }
    const ws::json::Value *lease = json_struct_field(*parsed, "lease");
    if (lease == nullptr || lease->is_null()) {
        return {};
    }
    if (!lease->is_object()) {
        return bridge_error("workspace: folder " + folder + ": the lease reply: json: cannot unmarshal " +
                            json_unmarshal_kind(*lease) +
                            " into Go struct field .lease of type struct { Idle float64 "
                            "\"json:\\\"idle_seconds\\\"\" }");
    }
    const ws::json::Value *idle = json_struct_field(*lease, "idle_seconds");
    if (idle == nullptr || idle->is_null()) {
        return {};
    }
    if (idle->kind() != ws::json::Value::Kind::Int) {
        return bridge_error("workspace: folder " + folder + ": the lease reply: json: cannot unmarshal " +
                            json_unmarshal_kind(*idle) +
                            " into Go struct field .lease.idle_seconds of type float64");
    }
    idle_out = std::strtod(idle->number_text().c_str(), nullptr);
    return {};
}

// workspaceLeaseHold (workspace_bridge.go:152-224): one folder leased on this
// pid, re-leased at a third of the lease's idle_seconds while the bridge lives.
struct BridgeLease {
    std::string folder;
    std::string label;
    bool renewing = false;
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    std::thread worker;
};

BridgeResult workspace_hold_folder(const std::string &folder, const std::string &label, BridgeLease &hold) {
    double idle = 0;
    BridgeResult leased = workspace_lease_now(folder, label, idle);
    if (leased.error) {
        return leased;
    }
    hold.folder = folder;
    hold.label = label;
    if (idle > 0) {
        hold.renewing = true;
        int64_t every_ns = static_cast<int64_t>(idle / 3.0 * 1e9);
        if (every_ns < 500000000) {
            every_ns = 500000000;
        }
        BridgeLease *self = &hold;
        const std::string leased_folder = folder;
        const std::string leased_label = label;
        self->worker = std::thread([self, leased_folder, leased_label, every_ns] {
            std::unique_lock<std::mutex> lock(self->mu);
            while (!self->stop) {
                // Go's renewal goroutine selects on ctx.Done() (workspace_bridge.go:184):
                // a stop signal ends the renewal even while the sandbox runs.
                if (self->cv.wait_for(lock, std::chrono::nanoseconds(every_ns),
                                      [&] { return self->stop || client_cancel_requested != 0; })) {
                    break;
                }
                lock.unlock();
                double ignored = 0;
                const BridgeResult renewed = workspace_lease_now(leased_folder, leased_label, ignored);
                if (renewed.error) {
                    write_stderr_text("workspace: folder " + leased_folder + ": lease renewal failed: " +
                                      renewed.message + "\n");
                }
                lock.lock();
            }
        });
    }
    return {};
}

void workspace_release_folder(BridgeLease &hold) {
    if (hold.renewing) {
        {
            std::lock_guard<std::mutex> lock(hold.mu);
            hold.stop = true;
        }
        hold.cv.notify_all();
        hold.worker.join();
    }
    // Go's release uses context.Background() for the unlease (workspace_bridge.go:221):
    // the drop still runs after the bridge's context was cancelled.
    const bool previous = control_cancel_enabled.exchange(false, std::memory_order_relaxed);
    const WorkspaceCallResult unlease =
        workspace_call({"folder", "-op", "unlease", "-id", hold.folder, "-pid", std::to_string(::getpid())});
    control_cancel_enabled.store(previous, std::memory_order_relaxed);
    if (unlease.error) {
        write_stderr_text("workspace: folder " + hold.folder + ": unlease: " + unlease.error->message + "\n");
    }
}

// workspaceRunView (workspace_bridge.go:229-239): what the bridge reads of a
// `folder ls --json` entry.
struct RunView {
    std::string id;
    std::string mount;
    std::string repo;
    std::string repo_mount;
    std::string git_source;
    std::string git_target;
    bool has_lease = false;
    int64_t lease_pid = 0;
    bool lease_live = false;
};

// workspaceRunViews (workspace_bridge.go:243-259): the caller's folders by id.
BridgeResult workspace_run_views(std::map<std::string, RunView> &views) {
    const ServiceResult service = workspace_service({"ls", "-json"});
    if (service.failure) {
        return bridge_error(service.failure->message);
    }
    const auto parsed = ws::json::parse(service.raw);
    if (!parsed) {
        return bridge_error(parsed.error());
    }
    if (parsed->is_null()) {
        return {};
    }
    if (!parsed->is_object()) {
        return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*parsed) +
                            " into Go value of type struct { Folders []*engine.workspaceRunView "
                            "\"json:\\\"folders\\\"\" }");
    }
    const ws::json::Value *list = json_struct_field(*parsed, "folders");
    if (list == nullptr || list->is_null()) {
        return {};
    }
    if (!list->is_array()) {
        return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*list) +
                            " into Go struct field .folders of type []*engine.workspaceRunView");
    }
    const std::vector<ws::json::Value> &items = list->array();
    for (std::size_t index = 0; index < items.size(); ++index) {
        const ws::json::Value &item = items[index];
        if (item.is_null()) {
            continue;
        }
        if (!item.is_object()) {
            return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(item) + " into .folders." +
                                std::to_string(index) + " of type engine.workspaceRunView");
        }
        RunView view;
        const std::string prefix = ".folders." + std::to_string(index) + ".";
        for (const auto &[key, target] : {std::pair{"id", &view.id}, std::pair{"mount", &view.mount},
                                          std::pair{"repo", &view.repo}, std::pair{"repo_mount", &view.repo_mount}}) {
            const ws::json::Value *value = json_struct_field(item, key);
            if (value == nullptr || value->is_null()) {
                continue;
            }
            if (value->kind() != ws::json::Value::Kind::String) {
                return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*value) +
                                    " into Go struct field " + prefix + key + " of type string");
            }
            *target = value->str();
        }
        if (const ws::json::Value *lease = json_struct_field(item, "lease"); lease != nullptr && !lease->is_null()) {
            if (!lease->is_object()) {
                return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*lease) +
                                    " into Go struct field " + prefix + "lease of type engine.workspaceFolderLease");
            }
            view.has_lease = true;
            if (const ws::json::Value *pid = json_struct_field(*lease, "pid"); pid != nullptr && !pid->is_null()) {
                if (!json_number_fits_int64(*pid)) {
                    return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*pid) +
                                        " into Go struct field " + prefix + "lease.pid of type int");
                }
                view.lease_pid = pid->integer();
            }
            if (const ws::json::Value *live = json_struct_field(*lease, "live"); live != nullptr && !live->is_null()) {
                if (live->kind() != ws::json::Value::Kind::Bool) {
                    return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*live) +
                                        " into Go struct field " + prefix + "lease.live of type bool");
                }
                view.lease_live = live->boolean();
            }
        }
        if (const ws::json::Value *store = json_struct_field(item, "git_store"); store != nullptr && !store->is_null()) {
            if (!store->is_object()) {
                return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*store) +
                                    " into Go struct field " + prefix +
                                    "git_store of type struct { Source string \"json:\\\"source\\\"\"; Target "
                                    "string \"json:\\\"target\\\"\" }");
            }
            for (const auto &[key, target] : {std::pair{"source", &view.git_source},
                                              std::pair{"target", &view.git_target}}) {
                const ws::json::Value *value = json_struct_field(*store, key);
                if (value == nullptr || value->is_null()) {
                    continue;
                }
                if (value->kind() != ws::json::Value::Kind::String) {
                    return bridge_error("json: cannot unmarshal " + json_unmarshal_kind(*value) + " into Go struct field " +
                                        prefix + "git_store." + key + " of type string");
                }
                *target = value->str();
            }
        }
        views[view.id] = std::move(view);
    }
    return {};
}

// Go's json.Marshal of a map sorts object keys; a map also keeps the last of
// duplicate keys, as the native document's json.Unmarshal into map[string]any
// does.
ws::json::Value sorted_json_object(const ws::json::Value &value) {
    switch (value.kind()) {
    case ws::json::Value::Kind::Object: {
        std::map<std::string, ws::json::Value> fields;
        for (const auto &entry : value.object()) {
            fields[entry.first] = sorted_json_object(entry.second);
        }
        std::vector<std::pair<std::string, ws::json::Value>> pairs;
        for (const auto &entry : fields) {
            pairs.emplace_back(entry.first, entry.second);
        }
        return ws::json::Value::object(std::move(pairs));
    }
    case ws::json::Value::Kind::Array: {
        std::vector<ws::json::Value> items;
        for (const auto &item : value.array()) {
            items.push_back(sorted_json_object(item));
        }
        return ws::json::Value::array(std::move(items));
    }
    default:
        return value;
    }
}

// encoding/json's floatEncoder (encode.go): a float64 is printed in fixed
// notation unless its magnitude is below 1e-6 or at least 1e21, in which case
// scientific, with the shortest round-tripping digits and Go's "e-0X" -> "e-X"
// cleanup.
std::string go_float64_text(double value) {
    const double magnitude = std::fabs(value);
    const bool scientific = magnitude != 0 && (magnitude < 1e-6 || magnitude >= 1e21);
    char buffer[128];
    const auto result = scientific
                            ? std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::scientific)
                            : std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::fixed);
    std::string out(buffer, result.ptr);
    if (scientific) {
        const std::size_t n = out.size();
        if (n >= 4 && out[n - 4] == 'e' && out[n - 3] == '-' && out[n - 2] == '0') {
            out[n - 2] = out[n - 1];
            out.pop_back();
        }
    }
    return out;
}

// The native document's json.Unmarshal into map[string]any: every number
// becomes a float64 (so 9007199254740993 prints 9007199254740992 and 1e21
// prints 1e+21), and a number past float64 is Go's UnmarshalTypeError text,
// whose field path and "Go struct field" prefix depend on the container.
std::expected<ws::json::Value, std::string> go_native_value(const ws::json::Value &value, const std::string &path,
                                                            bool parent_is_object) {
    switch (value.kind()) {
    case ws::json::Value::Kind::Int: {
        const std::string &text = value.number_text();
        errno = 0;
        char *end = nullptr;
        const double parsed = std::strtod(text.c_str(), &end);
        if (std::isinf(parsed)) {
            return std::unexpected(std::string("json: cannot unmarshal number ") + text + " into " +
                                   (parent_is_object ? "Go struct field " : "") + "." + path + " of type float64");
        }
        return ws::json::Value::number(go_float64_text(parsed));
    }
    case ws::json::Value::Kind::Array: {
        std::vector<ws::json::Value> items;
        for (std::size_t index = 0; index < value.array().size(); ++index) {
            const std::string child = path.empty() ? std::to_string(index) : path + "." + std::to_string(index);
            auto converted = go_native_value(value.array()[index], child, false);
            if (!converted) {
                return std::unexpected(converted.error());
            }
            items.push_back(std::move(*converted));
        }
        return ws::json::Value::array(std::move(items));
    }
    case ws::json::Value::Kind::Object: {
        // Go unmarshals the native document into map[string]any: a duplicate
        // key decodes its last value, so collapse each object last-wins here
        // before the bridge reads options and their chdir.
        std::map<std::string, ws::json::Value> fields;
        for (const auto &entry : value.object()) {
            const std::string child = path.empty() ? entry.first : path + "." + entry.first;
            auto converted = go_native_value(entry.second, child, true);
            if (!converted) {
                return std::unexpected(converted.error());
            }
            fields[entry.first] = std::move(*converted);
        }
        std::vector<std::pair<std::string, ws::json::Value>> pairs;
        pairs.reserve(fields.size());
        for (auto &field : fields) {
            pairs.emplace_back(field.first, std::move(field.second));
        }
        return ws::json::Value::object(std::move(pairs));
    }
    default:
        return value;
    }
}

// workspaceRunDocument (workspace_bridge.go:266-330,342-376): the recorded
// native document with the Workspace mounts appended: each attachment's bind,
// the git worktree's repository bind and /git-store objects, and each cache's
// read-only socket bind.
BridgeResult workspace_run_document(const ws::WorkspaceRecord &rec, const std::string &name, std::string &out) {
    ws::json::Value doc = ws::json::Value::object({});
    if (!rec.native.empty()) {
        const auto parsed = ws::json::parse(rec.native);
        if (!parsed) {
            return bridge_error("workspace: bridge " + name + ": the recorded native document: " + parsed.error());
        }
        if (!parsed->is_object()) {
            return bridge_error("workspace: bridge " + name + ": the recorded native document: json: cannot unmarshal " +
                                json_unmarshal_kind(*parsed) + " into Go value of type map[string]interface {}");
        }
        auto converted = go_native_value(*parsed, "", false);
        if (!converted) {
            return bridge_error("workspace: bridge " + name + ": the recorded native document: " + converted.error());
        }
        doc = std::move(*converted);
    }
    std::vector<ws::json::Value> options;
    bool options_present = false;
    if (const ws::json::Value *found = doc.field("options"); found != nullptr && found->is_array()) {
        options = found->array();
        options_present = true;
    }

    std::map<std::string, RunView> views;
    BridgeResult views_result = workspace_run_views(views);
    if (views_result.error) {
        return views_result;
    }
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        const auto found = views.find(attachment.folder);
        const RunView *view = found == views.end() ? nullptr : &found->second;
        if (view == nullptr || view->mount.empty()) {
            return bridge_error("workspace: bridge " + name + ": " + attachment.effective_kind() + " " +
                                attachment.base_name() + ": folder " + attachment.folder + " has no mount");
        }
        if (!view->has_lease || view->lease_pid != static_cast<int64_t>(::getpid()) || !view->lease_live) {
            const std::string lease_text =
                view->has_lease ? ("&{PID:" + std::to_string(view->lease_pid) + " Live:" +
                                   (view->lease_live ? "true" : "false") + "}")
                                : "<nil>";
            return bridge_error("workspace: bridge " + name + ": folder " + attachment.folder +
                                " is not leased by this bridge: " + lease_text);
        }
        options.push_back(ws::json::Value::object(
            {{"bind", ws::json::Value::array({ws::json::Value::string(view->mount),
                                               ws::json::Value::string(attachment.target)})}}));
        options_present = true;
    }

    // The folder's gitfile names its protected repository at an absolute path;
    // its alternates use the single /git-store mount. Only a GIT attachment
    // has one: an overlay folder is bound as its upper's mount alone.
    std::vector<const ws::WorkspaceAttachment *> git_attachments;
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        if (attachment.effective_kind() == ws::kAttachmentGit) {
            git_attachments.push_back(&attachment);
        }
    }
    std::string chdir;
    for (const ws::json::Value &option : options) {
        if (!option.is_object()) {
            continue;
        }
        const ws::json::Value *value = option.field("chdir");
        if (value == nullptr || !value->is_array() || value->array().empty()) {
            continue;
        }
        if (value->array().front().kind() == ws::json::Value::Kind::String) {
            chdir = value->array().front().str();
        }
    }
    const std::string normalized = ws::clean_path(chdir);
    const ws::WorkspaceAttachment *worktree = nullptr;
    for (const ws::WorkspaceAttachment *attachment : git_attachments) {
        if (git_attachments.size() == 1 || normalized == attachment->target ||
            normalized.starts_with(attachment->target + "/")) {
            worktree = attachment;
            break;
        }
    }
    if (worktree != nullptr) {
        const RunView &view = views.at(worktree->folder);
        const std::string objects = view.git_target + "/objects";
        if (view.repo.empty() || view.git_source.empty() || view.git_target.empty() || view.repo_mount.empty()) {
            return bridge_error("workspace: bridge " + name + ": folder " + worktree->folder +
                                " names no repository mount");
        }
        for (const ws::WorkspaceAttachment *attachment : git_attachments) {
            for (const std::string &dest : {view.repo, objects}) {
                if (dest == attachment->target || dest.starts_with(attachment->target + "/") ||
                    attachment->target.starts_with(dest + "/")) {
                    return bridge_error("workspace: bridge " + name + ": git " + attachment->git +
                                        " overlaps a managed Git mount");
                }
            }
        }
        options.push_back(ws::json::Value::object(
            {{"bind", ws::json::Value::array({ws::json::Value::string(view.repo_mount),
                                               ws::json::Value::string(view.repo)})}}));
        options.push_back(ws::json::Value::object(
            {{"ro-bind", ws::json::Value::array(
                             {ws::json::Value::string(ws::clean_path(ws::join_path(view.git_source, "objects"))),
                              ws::json::Value::string(objects)})}}));
        options_present = true;
    }

    // Every cache's socket is bound read-only at its target; only the socket
    // itself: the service's directory and data stay outside the container.
    for (const ws::WorkspaceCache &cache : rec.caches) {
        const auto sock = ws::workspace_cache_socket(cache.cache, "bridge " + name);
        if (!sock) {
            return bridge_error(sock.error().text.empty() ? sock.error().to_string() : sock.error().text);
        }
        if (*sock != cache.socket) {
            return bridge_error("workspace: bridge " + name + ": cache " + cache.cache +
                                " now names another socket than at up");
        }
        options.push_back(ws::json::Value::object(
            {{"ro-bind", ws::json::Value::array({ws::json::Value::string(cache.socket),
                                                  ws::json::Value::string(cache.target)})}}));
        options_present = true;
    }

    std::map<std::string, ws::json::Value> fields;
    for (const auto &entry : doc.object()) {
        fields[entry.first] = entry.second;
    }
    fields["options"] = options_present ? ws::json::Value::array(std::move(options)) : ws::json::Value::null();
    std::vector<std::pair<std::string, ws::json::Value>> pairs;
    for (const auto &entry : fields) {
        pairs.emplace_back(entry.first, entry.second);
    }
    out = sorted_json_object(ws::json::Value::object(std::move(pairs))).dump();
    return {};
}

// os.WriteFile(path, data, 0600): create/truncate and write every byte, the
// failure as Go's PathError text.
BridgeResult write_file_0600(const std::string &path, std::string_view data) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return bridge_error(ws::go_path_error("open", path, errno));
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            (void)::close(fd);
            return bridge_error(ws::go_path_error("write", path, err));
        }
        offset += static_cast<std::size_t>(n);
    }
    if (::close(fd) != 0) {
        return bridge_error(ws::go_path_error("close", path, errno));
    }
    return {};
}

int bridge_signal_write_fd = -1;

void bridge_signal_handler(int sig) {
    const int saved = errno;
    // Go's signal.NotifyContext cancels ctx on SIGTERM (main.go:113); SIGINT is
    // ignored inside workspaceRunSandbox and SIGHUP does not cancel it.
    if (sig == SIGTERM) {
        client_cancel_requested = 1;
    }
    if (bridge_signal_write_fd >= 0) {
        const unsigned char byte = static_cast<unsigned char>(sig);
        (void)::write(bridge_signal_write_fd, &byte, 1);
    }
    errno = saved;
}

// workspaceRunSandbox (workspace_bridge.go:381-440): bwrap runs with the run
// document; READY carries this process's pid; SIGINT stays with the sandbox,
// SIGTERM and SIGHUP are forwarded to it as SIGTERM, and the exit status is
// the sandbox's, or 128 + N when the bridge was stopped by signal N.
BridgeResult workspace_run_sandbox(const std::string &bwrap_bin, const std::string &run_file,
                                   const std::string &ready) {
    int signal_pipe[2] = {-1, -1};
    if (::pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        return bridge_error("workspace: spawning " + bwrap_bin + ": " + ws::go_errno_text(errno));
    }
    struct sigaction ignore_action {};
    ignore_action.sa_handler = SIG_IGN;
    sigemptyset(&ignore_action.sa_mask);
    struct sigaction handler_action {};
    handler_action.sa_handler = bridge_signal_handler;
    handler_action.sa_flags = SA_RESTART;
    sigemptyset(&handler_action.sa_mask);
    struct sigaction old_int {}, old_term {}, old_hup {};
    (void)::sigaction(SIGINT, &ignore_action, &old_int);
    (void)::sigaction(SIGTERM, &handler_action, &old_term);
    (void)::sigaction(SIGHUP, &handler_action, &old_hup);
    bridge_signal_write_fd = signal_pipe[1];
    const auto restore = [&]() {
        bridge_signal_write_fd = -1;
        (void)::sigaction(SIGINT, &old_int, nullptr);
        (void)::sigaction(SIGTERM, &old_term, nullptr);
        (void)::sigaction(SIGHUP, &old_hup, nullptr);
        if (signal_pipe[0] >= 0) {
            ::close(signal_pipe[0]);
            signal_pipe[0] = -1;
        }
        if (signal_pipe[1] >= 0) {
            ::close(signal_pipe[1]);
            signal_pipe[1] = -1;
        }
    };
    auto spawned = ws::sysx::spawn_inherited_session(bwrap_bin, {run_file});
    if (!spawned) {
        const int err = spawned.error();
        restore();
        std::string detail;
        if (bwrap_bin.find('/') == std::string::npos) {
            if (err == ENOENT) {
                detail = "exec: \"" + bwrap_bin + "\": executable file not found in $PATH";
            } else {
                detail = "exec: \"" + bwrap_bin + "\": " + ws::go_errno_text(err);
            }
        } else {
            detail = "fork/exec " + bwrap_bin + ": " + ws::go_errno_text(err);
        }
        return bridge_error("workspace: spawning " + bwrap_bin + ": " + detail);
    }
    const pid_t child = *spawned;
    const BridgeResult ready_result = write_file_0600(ready, std::to_string(::getpid()) + "\n");
    if (ready_result.error) {
        (void)::kill(child, SIGKILL);
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        restore();
        return bridge_error("workspace: reporting READY in " + ready + ": " + ready_result.message);
    }
    const ScopedFd child_pid_fd(static_cast<int>(::syscall(SYS_pidfd_open, child, 0)));
    int stopped = 0;
    int status = 0;
    bool exited = false;
    // A stop signal that landed after the last control call and before this
    // handler installed by main set client_cancel_requested; Go's ctx is
    // already cancelled when workspaceRunSandbox reaches its select and still
    // starts bwrap, writes READY and then stops the child with SIGTERM.
    if (client_cancel_requested != 0) {
        stopped = SIGTERM;
        (void)::kill(child, SIGTERM);
    }
    for (;;) {
        pollfd fds[2];
        fds[0] = {signal_pipe[0], POLLIN, 0};
        nfds_t count = 1;
        if (child_pid_fd.fd >= 0) {
            fds[1] = {child_pid_fd.fd, POLLIN, 0};
            count = 2;
        }
        const int rc = ::poll(fds, count, child_pid_fd.fd >= 0 ? -1 : 50);
        if (rc > 0 && (fds[0].revents & POLLIN) != 0) {
            unsigned char got = 0;
            while (::read(signal_pipe[0], &got, 1) == 1) {
                if (stopped == 0) {
                    stopped = static_cast<int>(got);
                }
                (void)::kill(child, SIGTERM);
            }
        }
        if (child_pid_fd.fd >= 0) {
            if (rc > 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                const pid_t got = ::waitpid(child, &status, WNOHANG);
                if (got == child) {
                    exited = true;
                    break;
                }
            }
        } else {
            const pid_t got = ::waitpid(child, &status, WNOHANG);
            if (got == child) {
                exited = true;
                break;
            }
        }
    }
    restore();
    if (!exited) {
        return bridge_error("workspace: wait for bwrap: " + ws::go_errno_text(errno));
    }
    if (stopped != 0) {
        return bridge_exit(128 + stopped);
    }
    if (WIFEXITED(status)) {
        return bridge_exit(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        // Go's ExitError.ExitCode() is -1 for a signaled child, and os.Exit(-1)
        // leaves the process with status 255 (not this file's -1 sentinel for
        // an unhandled workspace command).
        return bridge_exit(255);
    }
    return bridge_exit(0);
}

BridgeResult workspace_bridge(const std::string &name, int64_t up_pid, const std::string &bwrap_bin) {
    // loadWorkspaceRecord's workspaceRecordPath makes the state directory
    // first; its MkdirAll failure is the error loadWorkspaceRecord returns.
    const StateDirResult state = workspace_command_state_dir();
    if (!state.error.empty()) {
        return bridge_error(state.error);
    }
    const auto loaded = ws::load_workspace_record(name);
    if (!loaded) {
        std::string text = loaded.error().text;
        if (text.empty()) {
            text = ws::go_path_error(loaded.error().errno_value == EISDIR ? "read" : "open",
                                     ws::join_path(state.dir, name + ".json"), loaded.error().errno_value);
        }
        return bridge_error(text);
    }
    if (!loaded->has_value()) {
        return bridge_error("workspace: bridge " + name + ": no record of this caller");
    }
    const ws::WorkspaceRecord &rec = loaded->value();
    if (rec.uid != static_cast<int64_t>(::getuid())) {
        return bridge_error("workspace: bridge " + name + ": no record of this caller");
    }
    if (!rec.control_socket.empty()) {
        (void)::setenv("BUILD_SNAPSHOTTER_CONTROL", rec.control_socket.c_str(), 1);
    }
    BridgeResult waited = workspace_wait_go(name, up_pid);
    if (waited.error) {
        return waited;
    }

    std::vector<std::unique_ptr<BridgeLease>> held;
    const auto release_all = [&]() {
        for (auto it = held.rbegin(); it != held.rend(); ++it) {
            workspace_release_folder(**it);
        }
        held.clear();
    };
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        auto hold = std::make_unique<BridgeLease>();
        BridgeResult held_result = workspace_hold_folder(attachment.folder, "workspace:" + name, *hold);
        if (held_result.error) {
            release_all();
            return held_result;
        }
        held.push_back(std::move(hold));
    }

    std::string runtime_error;
    const std::string runtime = workspace_runtime_dir(&runtime_error);
    if (!runtime_error.empty()) {
        release_all();
        return bridge_error(runtime_error);
    }
    const std::string run_file = ws::clean_path(ws::join_path(runtime, name + ".yml"));
    const std::string ready = ws::clean_path(ws::join_path(runtime, name + ".ready"));
    const auto finish = [&](BridgeResult result) {
        // os.Remove (unlink, then rmdir): empty directories are removed too.
        int remove_error = 0;
        if (::unlink(run_file.c_str()) != 0) {
            remove_error = errno;
            if (::rmdir(run_file.c_str()) == 0) {
                remove_error = 0;
            } else if (errno != ENOTDIR) {
                remove_error = errno;
            }
        }
        if (remove_error != 0 && remove_error != ENOENT) {
            write_stderr_text("workspace: removing " + run_file + ": " +
                              ws::go_path_error("remove", run_file, remove_error) + "\n");
        }
        release_all();
        return result;
    };

    std::string document;
    BridgeResult doc_result = workspace_run_document(rec, name, document);
    if (doc_result.error) {
        return finish(doc_result);
    }
    document.push_back('\n');
    BridgeResult written = write_file_0600(run_file, document);
    if (written.error) {
        return finish(bridge_error("workspace: bridge " + name + ": writing " + run_file + ": " + written.message));
    }
    return finish(workspace_run_sandbox(bwrap_bin, run_file, ready));
}

void report_workspace_cancelled(const std::string &after, int exit_code, std::string_view op) {
    const std::string invocation = ws::control::new_request_id();
    const std::string line = ws::slog_text_line(
        "cancelled",
        {{"component", "workspace"}, {"op", std::string(op)}, {"request", invocation}, {"invocation", invocation},
         {"pid", std::to_string(::getpid())}, {"after", after}, {"exit", std::to_string(exit_code)}},
        "INFO");
    write_stderr_text(line);
}

// `workspace run-container` (workspace_bridge.go:36-51).
int workspace_run_container_command(const std::vector<std::string> &args) {
    ws::goflag::FlagSet flags("workspace run-container", ws::goflag::ErrorHandling::ContinueOnError);
    flags.Int("up-pid", 0, "the pid of the up that started this bridge");
    flags.String("bwrap", "", "the bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release, else bwrap)");
    if (!flags.Parse(args)) {
        const std::string text = flag_failure_output(flags);
        std::fwrite(text.data(), 1, text.size(), stderr);
        report_workspace_error(flags.error(), 2);
        return 2;
    }
    const std::vector<std::string> &positional = flags.args();
    const int64_t up_pid = flags.Int64Value("up-pid");
    if (positional.size() != 1 || up_pid <= 0) {
        report_workspace_error("workspace run-container needs --up-pid PID and one container name", 2);
        return 2;
    }
    const std::string bwrap_bin = workspace_bwrap_bin(flags.StringValue("bwrap"));
    const BridgeResult result = workspace_bridge(positional[0], up_pid, bwrap_bin);
    if (result.error) {
        report_workspace_error(result.message, 1);
        return 1;
    }
    return result.exit;
}

// ------------------------------------------------------------------ workspace up --name
//
// The container form of `workspace up` (internal/engine/workspace_up.go:308-404):
// the container file, its native document check, the record and the folders it
// reserves. The unit start and the bridge handshake are Part 2 of
// tests/WSCLIUP-PLAN.md.

struct ContainerValue {
    enum class Kind { Scalar, Sequence, Mapping };
    Kind kind = Kind::Scalar;
    std::string text;
    std::vector<ContainerValue> items;
    std::vector<std::pair<std::string, ContainerValue>> members;
};

const ContainerValue *container_member(const ContainerValue &object, std::string_view key) {
    for (const auto &member : object.members) {
        if (member.first == key) {
            return &member.second;
        }
    }
    return nullptr;
}

// yaml.v3's parser failure text: the scanner/parser problem with the 1-based
// line Go reports (the mapping project_yaml.cpp:318-336 uses for project
// files, without its "project file: " prefix).
std::string container_yaml_error(const yaml_parser_t &parser) {
    int line = 0;
    if (parser.context_mark.line != 0) {
        line = static_cast<int>(parser.context_mark.line);
        if (parser.error == YAML_SCANNER_ERROR) {
            ++line;
        }
    } else if (parser.problem_mark.line != 0) {
        line = static_cast<int>(parser.problem_mark.line);
        if (parser.error == YAML_SCANNER_ERROR) {
            ++line;
        }
    }
    const char *problem = parser.problem != nullptr ? parser.problem : "unknown problem parsing YAML content";
    if (line != 0) {
        return "yaml: line " + std::to_string(line) + ": " + problem;
    }
    return std::string("yaml: ") + problem;
}

struct YamlEventHolder {
    yaml_event_t event{};
    bool valid = false;
    bool parse_failed = false;
    ~YamlEventHolder() {
        if (valid) {
            yaml_event_delete(&event);
        }
    }
    bool next(yaml_parser_t &parser) {
        if (valid) {
            yaml_event_delete(&event);
            valid = false;
        }
        event = yaml_event_t{};
        parse_failed = false;
        if (!yaml_parser_parse(&parser, &event)) {
            parse_failed = true;
            return false;
        }
        valid = true;
        return true;
    }
};

// workspaceYAMLValue (workspace_up.go:172-208): every scalar is its text, a
// sequence an array, a mapping an object; anchors, aliases and explicit tags
// are refused (libyaml's event API keeps them visible where the document API
// resolves them away), as are non-scalar and repeated mapping keys.
bool container_node(yaml_parser_t &parser, YamlEventHolder &ev, ContainerValue &out, std::string &error) {
    constexpr std::string_view kRefused = "YAML aliases, anchors and explicit tags are not supported";
    switch (ev.event.type) {
    case YAML_ALIAS_EVENT:
        error = std::string(kRefused);
        return false;
    case YAML_SCALAR_EVENT: {
        const yaml_event_t &event = ev.event;
        if ((event.data.scalar.anchor != nullptr && *event.data.scalar.anchor != 0) || event.data.scalar.tag != nullptr) {
            error = std::string(kRefused);
            return false;
        }
        out.kind = ContainerValue::Kind::Scalar;
        out.text.assign(reinterpret_cast<const char *>(event.data.scalar.value), event.data.scalar.length);
        return true;
    }
    case YAML_SEQUENCE_START_EVENT: {
        const yaml_event_t &event = ev.event;
        if ((event.data.sequence_start.anchor != nullptr && *event.data.sequence_start.anchor != 0) ||
            event.data.sequence_start.tag != nullptr) {
            error = std::string(kRefused);
            return false;
        }
        out.kind = ContainerValue::Kind::Sequence;
        for (;;) {
            if (!ev.next(parser)) {
                return false;
            }
            if (ev.event.type == YAML_SEQUENCE_END_EVENT) {
                return true;
            }
            ContainerValue child;
            if (!container_node(parser, ev, child, error)) {
                return false;
            }
            out.items.push_back(std::move(child));
        }
    }
    case YAML_MAPPING_START_EVENT: {
        const yaml_event_t &event = ev.event;
        if ((event.data.mapping_start.anchor != nullptr && *event.data.mapping_start.anchor != 0) ||
            event.data.mapping_start.tag != nullptr) {
            error = std::string(kRefused);
            return false;
        }
        out.kind = ContainerValue::Kind::Mapping;
        for (;;) {
            if (!ev.next(parser)) {
                return false;
            }
            if (ev.event.type == YAML_MAPPING_END_EVENT) {
                return true;
            }
            std::string key;
            if (ev.event.type == YAML_SCALAR_EVENT) {
                key.assign(reinterpret_cast<const char *>(ev.event.data.scalar.value), ev.event.data.scalar.length);
            } else if (ev.event.type == YAML_ALIAS_EVENT) {
                key.assign(reinterpret_cast<const char *>(ev.event.data.alias.anchor));
            }
            bool duplicate = false;
            for (const auto &member : out.members) {
                if (member.first == key) {
                    duplicate = true;
                }
            }
            if (ev.event.type != YAML_SCALAR_EVENT || duplicate) {
                error = "invalid or duplicate mapping key " + ws::go_quote(key);
                return false;
            }
            if (!ev.next(parser)) {
                return false;
            }
            ContainerValue value;
            if (!container_node(parser, ev, value, error)) {
                return false;
            }
            out.members.emplace_back(std::move(key), std::move(value));
        }
    }
    default:
        error = "configuration must be a mapping";
        return false;
    }
}

// Go's json.Marshal of workspaceYAMLValue's map[string]any: object keys sorted
// at every level, strings HTML-escaped (ws::json::Value::dump).
ws::json::Value container_json_value(const ContainerValue &value) {
    switch (value.kind) {
    case ContainerValue::Kind::Scalar:
        return ws::json::Value::string(value.text);
    case ContainerValue::Kind::Sequence: {
        std::vector<ws::json::Value> items;
        items.reserve(value.items.size());
        for (const ContainerValue &item : value.items) {
            items.push_back(container_json_value(item));
        }
        return ws::json::Value::array(std::move(items));
    }
    case ContainerValue::Kind::Mapping: {
        std::vector<std::pair<std::string, ws::json::Value>> members;
        members.reserve(value.members.size());
        for (const auto &member : value.members) {
            members.emplace_back(member.first, container_json_value(member.second));
        }
        std::sort(members.begin(), members.end(),
                  [](const auto &left, const auto &right) { return left.first < right.first; });
        return ws::json::Value::object(std::move(members));
    }
    }
    return ws::json::Value::null();
}

struct MountsResult {
    bool ok = true;
    std::string error;
    std::vector<std::pair<std::string, std::string>> entries;
};

// workspaceMounts (workspace_up.go:215-256). KIND is Go's singular word
// ("git", "overlay", "cache"); TARGETS is shared by every list.
MountsResult workspace_mounts(const std::string &kind, bool (*name_ok_fn)(std::string_view),
                              const ContainerValue *value, std::vector<std::string> &targets,
                              const std::string &file) {
    MountsResult result;
    if (value == nullptr) {
        return result;
    }
    const auto fail = [&](std::string text) {
        result.ok = false;
        result.error = "workspace: " + file + ": " + std::move(text);
        return result;
    };
    if (value->kind != ContainerValue::Kind::Sequence) {
        return fail(kind + "s must be a list");
    }
    for (const ContainerValue &element : value->items) {
        if (element.kind != ContainerValue::Kind::Mapping || element.members.size() != 2) {
            return fail("each " + kind + " has exactly name and target");
        }
        const ContainerValue *name_value = container_member(element, "name");
        const ContainerValue *target_value = container_member(element, "target");
        if (name_value == nullptr || target_value == nullptr || name_value->kind != ContainerValue::Kind::Scalar ||
            target_value->kind != ContainerValue::Kind::Scalar) {
            return fail("each " + kind + " has exactly name and target");
        }
        const std::string &name = name_value->text;
        const std::string &target = target_value->text;
        bool repeated = false;
        for (const auto &prev : result.entries) {
            if (prev.first == name) {
                repeated = true;
            }
        }
        if (!name_ok_fn(name) || repeated) {
            return fail("invalid or repeated " + kind + " name " + ws::go_quote(name));
        }
        const bool canonical = !target.empty() && target.front() == '/' && !target.starts_with("//") &&
                               target != "/" && ws::clean_path(target) == target &&
                               target.find('\0') == std::string::npos;
        if (!canonical) {
            return fail(kind + " " + name + ": target must be a canonical absolute path other than /");
        }
        for (const std::string &other : targets) {
            if (other == target || target.starts_with(other + "/") || other.starts_with(target + "/")) {
                return fail(kind + " " + name + ": overlapping mount target " + ws::go_quote(target));
            }
        }
        targets.push_back(target);
        result.entries.emplace_back(name, target);
    }
    return result;
}

bool workspace_container_git_name_ok(std::string_view name) {
    return name_ok(name, 64); // projectName (project.go:56-58)
}

bool workspace_container_cache_name_ok(std::string_view name) {
    return name_ok(name, 48); // workspaceName (workspace.go:30)
}

struct ContainerLoad {
    std::string native;
    std::vector<ws::WorkspaceAttachment> attachments;
    std::vector<ws::WorkspaceCache> caches;
    std::string error;
};

// loadWorkspaceContainer (workspace_up.go:113-166).
ContainerLoad load_workspace_container(const std::string &file) {
    ContainerLoad out;
    auto bytes = ovl::sys::stdfs::read(file);
    if (!bytes) {
        const int err = bytes.error();
        out.error = "workspace: cannot read container YAML " + file + ": " +
                    ws::go_path_error(err == EISDIR ? "read" : "open", file, err);
        return out;
    }
    const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    yaml_parser_t parser;
    if (yaml_parser_initialize(&parser) == 0) {
        out.error = "workspace: cannot read container YAML " + file + ": yaml: parser initialization failed";
        return out;
    }
    struct ParserGuard {
        yaml_parser_t *parser;
        ~ParserGuard() { yaml_parser_delete(parser); }
    } guard{&parser};
    yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char *>(data.data()), data.size());
    YamlEventHolder ev;
    const auto yaml_parse_error = [&]() -> std::string {
        return "workspace: cannot read container YAML " + file + ": " + container_yaml_error(parser);
    };
    if (!ev.next(parser) || ev.event.type != YAML_STREAM_START_EVENT) {
        out.error = yaml_parse_error();
        return out;
    }
    if (!ev.next(parser)) {
        out.error = yaml_parse_error();
        return out;
    }
    if (ev.event.type == YAML_STREAM_END_EVENT) {
        out.error = "workspace: " + file + ": container YAML must be a mapping";
        return out;
    }
    if (ev.event.type != YAML_DOCUMENT_START_EVENT) {
        out.error = yaml_parse_error();
        return out;
    }
    if (!ev.next(parser)) {
        out.error = yaml_parse_error();
        return out;
    }
    if (ev.event.type == YAML_DOCUMENT_END_EVENT) {
        out.error = "workspace: " + file + ": container YAML must be a mapping";
        return out;
    }
    ContainerValue root;
    std::string value_error;
    if (!container_node(parser, ev, root, value_error)) {
        out.error = ev.parse_failed ? yaml_parse_error() : "workspace: " + file + ": " + value_error;
        return out;
    }
    if (!ev.next(parser)) {
        out.error = yaml_parse_error();
        return out;
    }
    if (ev.event.type != YAML_DOCUMENT_END_EVENT) {
        out.error = parser.problem != nullptr ? yaml_parse_error()
                                              : "workspace: cannot read container YAML " + file +
                                                    ": yaml: did not find expected <document start>";
        return out;
    }
    if (root.kind != ContainerValue::Kind::Mapping) {
        out.error = "workspace: " + file + ": container YAML must be a mapping";
        return out;
    }
    if (container_member(root, "volumes") != nullptr) {
        out.error = "workspace: " + file + ": unknown key volumes; use gits";
        return out;
    }
    std::vector<std::string> targets;
    const MountsResult gits =
        workspace_mounts("git", workspace_container_git_name_ok, container_member(root, "gits"), targets, file);
    if (!gits.ok) {
        out.error = gits.error;
        return out;
    }
    const MountsResult overlays =
        workspace_mounts("overlay", workspace_container_git_name_ok, container_member(root, "overlays"), targets, file);
    if (!overlays.ok) {
        out.error = overlays.error;
        return out;
    }
    const MountsResult caches =
        workspace_mounts("cache", workspace_container_cache_name_ok, container_member(root, "caches"), targets, file);
    if (!caches.ok) {
        out.error = caches.error;
        return out;
    }
    for (const auto &[name, target] : gits.entries) {
        out.attachments.push_back(ws::WorkspaceAttachment{std::string(ws::kAttachmentGit), name, target, {}});
    }
    for (const auto &[name, target] : overlays.entries) {
        out.attachments.push_back(ws::WorkspaceAttachment{std::string(ws::kAttachmentOverlay), name, target, {}});
    }
    for (const auto &[name, target] : caches.entries) {
        out.caches.push_back(ws::WorkspaceCache{name, target, {}});
    }
    std::vector<std::pair<std::string, ws::json::Value>> native;
    for (const auto &member : root.members) {
        if (member.first == "gits" || member.first == "overlays" || member.first == "caches") {
            continue;
        }
        native.emplace_back(member.first, container_json_value(member.second));
    }
    std::sort(native.begin(), native.end(), [](const auto &left, const auto &right) { return left.first < right.first; });
    out.native = ws::json::Value::object(std::move(native)).dump();
    return out;
}

struct ExecResult {
    std::string out;
    int code = -1;
    std::string error;
};

// Go's exec start failure text (os/exec): a bare name LookPath cannot find is
// exec.Error; anything execve refuses is the PathError with op fork/exec.
std::string go_exec_start_error(const std::string &program, int err) {
    if (err == ENOENT && program.find('/') == std::string::npos) {
        return "exec: " + ws::go_quote(program) + ": executable file not found in $PATH";
    }
    if (err == EACCES && program.find('/') == std::string::npos) {
        return "exec: " + ws::go_quote(program) + ": permission denied";
    }
    return "fork/exec " + program + ": " + ws::go_errno_text(err);
}

// workspaceExec (workspace_up.go:295-306): ARGV in its own session with
// combined stdout/stderr and its exit status; error only when it could not be
// started at all. Go's exec.CommandContext refuses to start a child once ctx is
// done (exec.Cmd.Start returns ctx.Err()); once started, os/exec watchCtx kills
// it on ctx.Done and Wait returns the child's own *ExitError (exit -1 for a
// signalled child) in preference to the watcher's ctx.Err(), applying ctx.Err()
// only when Cancel delivered the kill and Process.Wait reported no error (exit
// 0). The child is reaped as soon as it exits, independently of the output
// pipe (Go's CombinedOutput calls Wait immediately; a grandchild may hold the
// pipe open): measured with a Go probe, exit 3 plus cancel gives ExitError(3),
// a sleep killed by cancel gives ExitError(-1), and an exit-0 child whose kill
// lands on its zombie before reaping gives context.Canceled, while one reaped
// before the signal is a success.
ExecResult workspace_exec(const std::string &program, const std::vector<std::string> &args) {
    ExecResult result;
    if (command_cancel_requested()) {
        result.code = -1;
        result.error = "context canceled";
        return result;
    }
    auto spawned = ws::sysx::spawn_piped_session(program, args, {}, "", true);
    if (!spawned) {
        result.error = go_exec_start_error(program, spawned.error());
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    child.stdin_write.reset();
    const int out_fd = child.stdout_read.as_raw_fd();
    std::string out;
    char buffer[4096];
    std::optional<int> status;
    bool cancel_handled = false;
    bool kill_delivered = false;
    bool eof = false;
    while (!eof || !status) {
        if (!status && !cancel_handled && command_cancel_requested()) {
            cancel_handled = true;
            if (child.pid > 0 && ::kill(child.pid, SIGKILL) == 0) {
                kill_delivered = true;
            }
        }
        if (!status) {
            const auto polled = ovl::sys::try_wait(child.pid);
            if (!polled) {
                status = -1;
            } else if (*polled) {
                status = **polled;
            }
        }
        if (eof) {
            if (!status) {
                (void)::poll(nullptr, 0, 20);
            }
            continue;
        }
        pollfd fd{out_fd, POLLIN, 0};
        const int ready = ::poll(&fd, 1, 20);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            eof = true;
            continue;
        }
        if (ready == 0) {
            continue;
        }
        const ssize_t n = ::read(out_fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            eof = true;
            continue;
        }
        if (n == 0) {
            eof = true;
            continue;
        }
        out.append(buffer, static_cast<std::size_t>(n));
    }
    child.stdout_read.reset();
    result.out = std::move(out);
    const int code = *status;
    if (code == 0 && kill_delivered) {
        result.code = -1;
        result.error = "context canceled";
        return result;
    }
    result.code = code;
    return result;
}

struct WorkspaceLock {
    int fd = -1;
    WorkspaceLock() = default;
    explicit WorkspaceLock(int raw) : fd(raw) {}
    WorkspaceLock(const WorkspaceLock &) = delete;
    WorkspaceLock &operator=(const WorkspaceLock &) = delete;
    WorkspaceLock(WorkspaceLock &&other) noexcept : fd(other.fd) { other.fd = -1; }
    WorkspaceLock &operator=(WorkspaceLock &&other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    ~WorkspaceLock() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};
static_assert(!std::is_copy_constructible_v<WorkspaceLock>);
static_assert(!std::is_copy_assignable_v<WorkspaceLock>);
static_assert(std::is_move_constructible_v<WorkspaceLock>);

// lockWorkspace (workspace.go:213-227): the container's flock on
// <state>/NAME.lock, refused when another up/down holds it.
std::optional<Failure> lock_workspace(const std::string &name, const std::string &state_dir, WorkspaceLock &lock) {
    const std::string lock_path = ws::join_path(state_dir, name + ".lock");
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int err = errno;
        return Failure{ws::go_path_error("open", lock_path, err), 1};
    }
    lock.fd = fd;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        return Failure{"workspace: container " + name + ": another workspace up/down holds its lock", 1};
    }
    return std::nullopt;
}

// workspaceFolderID (workspace.go:234-237).
std::string workspace_folder_id(int uid, const std::string &name, const std::string &git) {
    const std::string input = std::to_string(uid) + std::string(1, '\0') + name + std::string(1, '\0') + git;
    ws::Sha256 digest;
    ws::sha256_update(digest, reinterpret_cast<const uint8_t *>(input.data()), input.size());
    return "w" + ws::sha256_hex(digest).substr(0, 20);
}

// controlPath (daemon.go:1539-1544): the recorded control socket; unlike
// dialControl it has no test-build refusal of the default.
std::string workspace_control_path() {
    const std::string env = ws::sysx::get_env(ws::control::kControlEnv);
    if (!env.empty()) {
        return env;
    }
    return std::string(ws::control::kLiveSocket);
}

std::string io_error_text(const ws::IoError &error) {
    return error.text.empty() ? error.to_string() : error.text;
}

// workspaceCheckNative (workspace_up.go:262-285): `bwrap --check FILE` on the
// native document before anything is reserved.
std::optional<Failure> workspace_check_native(const std::string &bwrap_bin, const std::string &native,
                                              const std::string &name) {
    std::string mkdir_error;
    const std::string dir = workspace_runtime_dir(&mkdir_error);
    if (!mkdir_error.empty()) {
        return Failure{mkdir_error, 1};
    }
    const std::string pattern = ws::join_path(dir, "check-" + name + "-XXXXXX.yml");
    std::vector<char> template_text(pattern.begin(), pattern.end());
    template_text.push_back('\0');
    const int fd = ::mkstemps(template_text.data(), 4);
    if (fd < 0) {
        const int err = errno;
        return Failure{ws::go_path_error("open", ws::join_path(dir, "check-" + name + "-*.yml"), err), 1};
    }
    const std::string path(template_text.data());
    const std::string body = native + "\n";
    ssize_t wrote = 0;
    while (static_cast<std::size_t>(wrote) < body.size()) {
        const ssize_t n = ::write(fd, body.data() + wrote, body.size() - static_cast<std::size_t>(wrote));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        wrote += n;
    }
    const int write_err = static_cast<std::size_t>(wrote) == body.size() ? 0 : errno;
    const int close_err = ::close(fd);
    struct Remover {
        std::string path;
        ~Remover() { ::unlink(path.c_str()); }
    } remover{path};
    if (write_err != 0) {
        return Failure{ws::go_path_error("write", path, write_err), 1};
    }
    (void)close_err;
    const ExecResult run = workspace_exec(bwrap_bin, {"--check", path});
    if (!run.error.empty()) {
        return Failure{"workspace: container " + name + ": the native configuration could not be checked with " +
                           bwrap_bin + ": " + run.error,
                       1};
    }
    if (run.code != 0) {
        return Failure{"workspace: container " + name + ": the native configuration is refused: " +
                           ws::trim_space(run.out),
                       1};
    }
    return std::nullopt;
}

struct UpAttempt {
    std::vector<std::string> created;
    std::vector<std::string> leased;
    bool started = false;
};

// removeIfExists (workspace_up.go:619-623): remove PATH, printing Go's
// "workspace: removing PATH: remove PATH: ERRNO" line for any failure other
// than an absent one.
void remove_if_exists(const std::string &path) {
    // os.Remove: unlink, then rmdir for a directory (EISDIR/EPERM/EACCES);
    // the reported PathError carries the operation that failed last.
    int err = 0;
    if (::unlink(path.c_str()) != 0) {
        err = errno;
        if (err == EISDIR || err == EPERM || err == EACCES) {
            if (::rmdir(path.c_str()) == 0) {
                return;
            }
            err = errno;
        }
    }
    if (err != 0 && err != ENOENT) {
        std::fprintf(stderr, "workspace: removing %s: %s\n", path.c_str(), ws::go_path_error("remove", path, err).c_str());
    }
}

// workspaceLogPath (workspace_logs.go:25-31): <runtime>/NAME.log.
std::optional<Failure> workspace_log_path(const std::string &name, std::string &path) {
    std::string mkdir_error;
    const std::string dir = workspace_runtime_dir(&mkdir_error);
    if (!mkdir_error.empty()) {
        return Failure{mkdir_error, 1};
    }
    path = ws::join_path(dir, name + ".log");
    return std::nullopt;
}

// workspaceLogTail (workspace_logs.go:35-48): the last LIMIT bytes of the
// unit's log, or the sentence naming the file when it wrote nothing.
std::string workspace_log_tail(const std::string &name, std::size_t limit) {
    std::string path;
    if (workspace_log_path(name, path)) {
        return "no output";
    }
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes || bytes->empty()) {
        return "no output (the unit wrote nothing; log " + path + ")";
    }
    std::string text(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    if (text.size() > limit) {
        text = text.substr(text.size() - limit);
    }
    while (!text.empty() && text.back() == '\n') {
        text.pop_back();
    }
    return text;
}

// workspaceUnitEnv (workspace_up.go:562-571): the caller's environment the unit
// and the bridge inherit, as -E pairs.
std::vector<std::string> workspace_unit_env(const std::string &bwrap_bin) {
    std::vector<std::string> env;
    for (const char *key : {"BUILD_SNAPSHOTTER_CONTROL", "PATH", "HOME", "XDG_STATE_HOME", "XDG_RUNTIME_DIR"}) {
        const std::string value = ws::sysx::get_env(key);
        if (!value.empty()) {
            env.push_back(std::string(key) + "=" + value);
        }
    }
    env.push_back("BWRAP_BIN=" + bwrap_bin);
    return env;
}

// workspaceRunUnit (workspace_up.go:573-583): the transient systemd-run --user
// unit whose ExecStart is `workspace run-container`.
ExecResult workspace_run_unit(const std::string &unit, const std::string &log_path,
                              const std::vector<std::string> &env, const std::vector<std::string> &argv) {
    std::vector<std::string> args{"--user", "--quiet", "--collect", "--unit=" + unit,
                                  "-p", "Type=exec", "-p", "KillMode=mixed", "-p", "TimeoutStopSec=30",
                                  "-p", "StandardOutput=append:" + log_path,
                                  "-p", "StandardError=append:" + log_path};
    for (const std::string &kv : env) {
        args.push_back("-E");
        args.push_back(kv);
    }
    args.insert(args.end(), argv.begin(), argv.end());
    return workspace_exec("systemd-run", args);
}

// os.Executable: the /proc/self/exe target.
std::optional<Failure> executable_path(std::string &path) {
    std::vector<char> buffer(256);
    for (;;) {
        const ssize_t n = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (n < 0) {
            const int err = errno;
            return Failure{ws::go_path_error("readlink", "/proc/self/exe", err), 1};
        }
        if (static_cast<std::size_t>(n) < buffer.size()) {
            path.assign(buffer.data(), static_cast<std::size_t>(n));
            return std::nullopt;
        }
        buffer.resize(buffer.size() * 2);
    }
}

// workspaceReleaseGo (workspace_up.go:589-616): hand the bridge its go-ahead
// through the fifo without blocking; report the unit's failure if it died.
std::optional<Failure> workspace_release_go(const std::string &name, const std::string &unit, int pid,
                                            const std::string &fifo) {
    for (;;) {
        const int fd = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            const char go[] = "go\n";
            ssize_t wrote = 0;
            int write_err = 0;
            while (wrote < 3) {
                const ssize_t n = ::write(fd, go + wrote, static_cast<std::size_t>(3 - wrote));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    write_err = errno;
                    break;
                }
                wrote += n;
            }
            ::close(fd);
            if (write_err != 0) {
                return Failure{ws::go_path_error("write", fifo, write_err), 1};
            }
            return std::nullopt;
        }
        const int err = errno;
        if (err != ENXIO) {
            return Failure{"workspace: container " + name + ": the handshake fifo " + fifo + ": " +
                               ws::go_path_error("open", fifo, err),
                           1};
        }
        const UnitShowResult st = workspace_unit_show(unit);
        if (!st.error.empty()) {
            return Failure{st.error, 1};
        }
        const auto field = [&](const std::string &key) -> std::string {
            const auto it = st.fields.find(key);
            return it == st.fields.end() ? std::string() : it->second;
        };
        if (field("ActiveState") != "active" || field("MainPID") != std::to_string(pid)) {
            return Failure{"workspace: container " + name + " failed to start (unit " + unit + ": " +
                               field("ActiveState") + "/" + field("Result") + " status " +
                               field("ExecMainStatus") + "): " + workspace_log_tail(name, 2000),
                           1};
        }
        if (command_cancel_requested()) {
            return Failure{"context canceled", 1};
        }
        (void)::poll(nullptr, 0, 20);
        if (command_cancel_requested()) {
            return Failure{"context canceled", 1};
        }
    }
}

// workspaceWaitReady (workspace_up.go:508-530): block until the bridge reports
// READY, giving up when the unit is no longer the one this up started.
std::optional<Failure> workspace_wait_ready(const std::string &name, const std::string &unit, int pid,
                                            const std::string &ready) {
    for (;;) {
        struct stat st {};
        if (::stat(ready.c_str(), &st) == 0) {
            return std::nullopt;
        }
        const UnitShowResult show = workspace_unit_show(unit);
        if (!show.error.empty()) {
            return Failure{show.error, 1};
        }
        const auto field = [&](const std::string &key) -> std::string {
            const auto it = show.fields.find(key);
            return it == show.fields.end() ? std::string() : it->second;
        };
        if (field("ActiveState") != "active" || field("MainPID") != std::to_string(pid)) {
            return Failure{"workspace: container " + name + " failed to start (unit " + unit + ": " +
                               field("ActiveState") + "/" + field("Result") + " status " +
                               field("ExecMainStatus") + "): " + workspace_log_tail(name, 2000),
                           1};
        }
        if (command_cancel_requested()) {
            return Failure{"context canceled", 1};
        }
        (void)::poll(nullptr, 0, 50);
        if (command_cancel_requested()) {
            return Failure{"context canceled", 1};
        }
    }
}

// workspaceUnleaseFree (workspace.go:527-529): drop a lease on the caller's own
// pid; a refusal is ignored.
void workspace_unlease_free(const std::string &folder) {
    (void)workspace_call({"folder", "-op", "unlease", "-id", folder, "-pid", std::to_string(::getpid())});
}

// workspaceUnwind (workspace_up.go:535-558): stop a started unit and wait for
// it, drop the leases, release the folders this attempt created, then restore
// the old record or remove the new one.
Failure workspace_unwind(const std::string &name, const std::string &unit, const std::optional<ws::WorkspaceRecord> &old,
                         const UpAttempt &attempt, Failure cause) {
    if (attempt.started) {
        const StopUnitResult stopped = workspace_stop_unit(unit);
        if (!stopped.error.empty()) {
            return Failure{cause.message + "; and the unit could not be confirmed stopped: " + stopped.error,
                           cause.exit_code};
        }
        (void)workspace_systemctl({"reset-failed", unit});
    }
    for (const std::string &folder : attempt.leased) {
        workspace_unlease_free(folder);
    }
    for (const std::string &folder : attempt.created) {
        (void)workspace_call({"folder", "-op", "release", "-id", folder});
    }
    auto path = ws::workspace_record_path(name);
    if (!path) {
        return cause;
    }
    if (!old) {
        (void)::unlink(path->c_str());
        return cause;
    }
    if (auto saved = ws::save_workspace_record(*old); !saved) {
        return Failure{cause.message + "; and the previous record could not be restored: " + io_error_text(saved.error()),
                       cause.exit_code};
    }
    return cause;
}

// The reserve's deferred removals: READY first, then the fifo (Go's defer order).
struct HandshakeRemover {
    std::string fifo;
    std::string ready;
    ~HandshakeRemover() {
        remove_if_exists(ready);
        remove_if_exists(fifo);
    }
};

// workspaceReserve (workspace_up.go:427-504): save the record, make the
// folders, start the unit, lease the folders on its main process, give the
// bridge its go-ahead and wait for READY.
std::optional<Failure> workspace_reserve(const ws::WorkspaceRecord &rec, const std::string &unit,
                                         const std::string &bwrap_bin, UpAttempt &attempt) {
    if (auto saved = ws::save_workspace_record(rec); !saved) {
        return Failure{io_error_text(saved.error()), 1};
    }
    const FoldersResult folders = workspace_folders();
    if (folders.failure) {
        return folders.failure;
    }
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        const auto found = folders.folders.find(attachment.folder);
        if (found != folders.folders.end()) {
            if (found->second.project != attachment.base_name()) {
                return Failure{"workspace: folder " + attachment.folder + " belongs to project " +
                                   found->second.project + ", not to " + attachment.effective_kind() + " " +
                                   attachment.base_name(),
                               1};
            }
            continue;
        }
        const ServiceResult service =
            workspace_service({"create", "-project", attachment.git, "-id", attachment.folder, "-json"});
        if (service.failure) {
            return service.failure;
        }
        attempt.created.push_back(attachment.folder);
    }
    std::string mkdir_error;
    const std::string dir = workspace_runtime_dir(&mkdir_error);
    if (!mkdir_error.empty()) {
        return Failure{mkdir_error, 1};
    }
    const std::string fifo = ws::join_path(dir, rec.name + ".go");
    const std::string ready = ws::join_path(dir, rec.name + ".ready");
    remove_if_exists(ready);
    remove_if_exists(fifo);
    HandshakeRemover remover{fifo, ready};
    if (::mkfifo(fifo.c_str(), 0600) != 0) {
        const int err = errno;
        return Failure{"workspace: container " + rec.name + ": the handshake fifo " + fifo + ": " +
                           ws::go_errno_text(err),
                       1};
    }
    std::string self;
    if (const auto failure = executable_path(self); failure) {
        return failure;
    }
    const std::vector<std::string> argv{self, "run-container", "--up-pid", std::to_string(::getpid()),
                                        "--bwrap", bwrap_bin, rec.name};
    std::string log_path;
    if (const auto failure = workspace_log_path(rec.name, log_path); failure) {
        return failure;
    }
    const ExecResult run = workspace_run_unit(unit, log_path, workspace_unit_env(bwrap_bin), argv);
    if (!run.error.empty()) {
        return Failure{"workspace: systemd-run --user " + unit + ": " + run.error, 1};
    }
    if (run.code != 0) {
        return Failure{"workspace: systemd-run --user " + unit + " failed (exit " + std::to_string(run.code) +
                           "): " + ws::trim_space(run.out),
                       1};
    }
    attempt.started = true;
    const UnitShowResult show = workspace_unit_show(unit);
    if (!show.error.empty()) {
        return Failure{show.error, 1};
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = show.fields.find(key);
        return it == show.fields.end() ? std::string() : it->second;
    };
    int pid = 0;
    {
        const std::string main_pid = field("MainPID");
        errno = 0;
        char *end = nullptr;
        const long parsed = std::strtol(main_pid.c_str(), &end, 10);
        if (!main_pid.empty() && errno == 0 && end != nullptr && *end == '\0' && parsed >= -2147483648L &&
            parsed <= 2147483647L) {
            pid = static_cast<int>(parsed);
        }
    }
    if (pid == 0) {
        return Failure{"workspace: unit " + unit + " has no main process after its start (" +
                           field("ActiveState") + "/" + field("Result") + ")",
                       1};
    }
    for (const ws::WorkspaceAttachment &attachment : rec.attachments) {
        const ServiceResult lease = workspace_service(
            {"lease", "-id", attachment.folder, "-pid", std::to_string(pid), "-label", "workspace:" + rec.name, "-json"});
        if (lease.failure) {
            return Failure{"workspace: folder " + attachment.folder + ": " + lease.failure->message +
                               ". One sandbox per folder: refusing a second one",
                           lease.failure->exit_code};
        }
        attempt.leased.push_back(attachment.folder);
    }
    if (const auto failure = workspace_release_go(rec.name, unit, pid, fifo); failure) {
        return failure;
    }
    return workspace_wait_ready(rec.name, unit, pid, ready);
}

std::optional<Failure> workspace_up(const std::string &file, const std::string &name, const std::string &bwrap_flag) {
    if (!name_ok(name, 48)) {
        return Failure{"workspace: container name " + ws::go_quote(name) +
                           " must match ^[a-z0-9][a-z0-9-]{0,47}$",
                       1};
    }
    const std::string bwrap = workspace_bwrap_bin(bwrap_flag);
    ContainerLoad container = load_workspace_container(file);
    if (!container.error.empty()) {
        return Failure{container.error, 1};
    }
    for (ws::WorkspaceCache &cache : container.caches) {
        auto sock = ws::workspace_cache_socket(cache.cache, file);
        if (!sock) {
            return Failure{io_error_text(sock.error()), 1};
        }
        cache.socket = *sock;
    }
    if (const auto refusal = workspace_check_native(bwrap, container.native, name); refusal) {
        return *refusal;
    }
    const std::string unit = "overlayfs-workspace-" + name + ".service";
    const StateDirResult state = workspace_command_state_dir();
    if (!state.error.empty()) {
        return Failure{state.error, 1};
    }
    WorkspaceLock lock;
    if (const auto refusal = lock_workspace(name, state.dir, lock); refusal) {
        return *refusal;
    }
    const auto loaded = ws::load_workspace_record(name);
    if (!loaded) {
        return Failure{workspace_record_read_error(name, state.dir, loaded.error()), 1};
    }
    const std::optional<ws::WorkspaceRecord> old = *loaded;
    const UnitShowResult unit_state = workspace_unit_show(unit);
    if (!unit_state.error.empty()) {
        return Failure{unit_state.error, 1};
    }
    const auto field = [&](const std::string &key) -> std::string {
        const auto it = unit_state.fields.find(key);
        return it == unit_state.fields.end() ? std::string() : it->second;
    };
    if (workspace_unit_active(field("ActiveState"))) {
        return Failure{"workspace: container " + name + " is already up (unit " + unit + ")", 1};
    }
    (void)workspace_systemctl({"reset-failed", unit});

    ws::WorkspaceRecord rec;
    rec.name = name;
    rec.uid = static_cast<int64_t>(::getuid());
    rec.unit = unit;
    // saveWorkspaceRecord encodes with SetIndent("", " "): a json.RawMessage
    // field is indented one level inside the record; the bytes keep Go's
    // json.Marshal escaping of the compact native document.
    {
        const auto parsed = ws::json::parse(container.native);
        rec.native = parsed ? parsed->dump_indent(" ", " ") : container.native;
    }
    for (ws::WorkspaceAttachment attachment : container.attachments) {
        attachment.folder = workspace_folder_id(static_cast<int>(::getuid()), name, attachment.git);
        rec.attachments.push_back(std::move(attachment));
    }
    rec.caches = container.caches;
    rec.attachments_null = rec.attachments.empty();
    rec.caches_null = rec.caches.empty();
    rec.control_socket = workspace_control_path();
    UpAttempt attempt;
    if (const auto failure = workspace_reserve(rec, unit, bwrap, attempt); failure) {
        return workspace_unwind(name, unit, old, attempt, *failure);
    }
    const std::string line = "container " + name + " is up (unit " + unit + ")\n";
    (void)write_stdout_all(line);
    return std::nullopt;
}

int workspace_up_name_command(const std::vector<std::string> &args) {
    ws::goflag::FlagSet flags("workspace up", ws::goflag::ErrorHandling::ContinueOnError);
    flags.String("f", "", "the container file");
    flags.String("name", "", "the container's name");
    flags.String("bwrap", "", "the bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release, else bwrap)");
    if (!flags.Parse(args)) {
        const std::string text = flag_failure_output(flags);
        std::fwrite(text.data(), 1, text.size(), stderr);
        report_workspace_error(flags.error(), 2);
        return workspace_error_exit;
    }
    if (!flags.args().empty()) {
        report_workspace_error("unexpected argument " + ws::go_quote(flags.args().front()), 2);
        return workspace_error_exit;
    }
    const std::string file = flags.StringValue("f");
    const std::string name = flags.StringValue("name");
    if (file.empty() || name.empty()) {
        report_workspace_error("workspace up needs -f FILE and --name NAME", 2);
        return workspace_error_exit;
    }
    // Go's Main runs the whole program under signal.NotifyContext(SIGINT,
    // SIGTERM) (main.go:113); a stop signal cancels ctx and main reports the
    // error as the level=INFO "cancelled" line (main.go:128-132).
    const std::optional<Failure> failure = workspace_up(file, name, flags.StringValue("bwrap"));
    if (failure) {
        return report_failure(*failure);
    }
    return 0;
}

int workspace_frontend(ws::control::Call &request) {
    const std::string &command = request.argv.front();
    const std::vector<std::string> args = tail(request.argv);
    if (command == "service-logs") {
        request.argv.front() = "logs";
    } else if (command == "sweep") {
        if (flag_before(args, "apply")) {
            report_workspace_error("sweep -apply is the service's: it runs on the daemon's own machine "
                                   "(`workspaced sweep -config FILE -apply`); this program prints the plan", 2);
            return workspace_error_exit;
        }
    } else if (command == "folder") {
        const std::string usage = "usage: folder create --project P [--name N] [--base REV] [--json] | folder release ID | folder ls [--json] | folder status ID | folder rechain ID [--base REV] [--json] | folder lease ID [--pid PID] [--label L] [--json] | folder unlease ID [--pid PID]";
        if (args.empty() || (args[0] != "create" && args[0] != "release" && args[0] != "ls" && args[0] != "status" && args[0] != "rechain" && args[0] != "lease" && args[0] != "unlease")) {
            report_workspace_error(usage, 2, "folder");
            return workspace_error_exit;
        }
        const std::string op = args[0];
        ws::goflag::FlagSet flags("folder " + op, ws::goflag::ErrorHandling::ContinueOnError);
        flags.String("project", "", "project name (create)");
        flags.String("name", "", "folder id (create; default: a generated one)");
        flags.String("base", "", "base commit: a revision of the repository in the current directory (create, rechain)");
        flags.Bool("json", false, "print one JSON object");
        flags.Int("pid", static_cast<int>(::getppid()), "holder process (lease, unlease; default: the caller's parent)");
        flags.String("label", "", "holder label (lease)");
        std::vector<std::string> rest = tail(args);
        std::vector<std::string> positional;
        while (!rest.empty()) {
            if (!flags.Parse(rest)) {
                const std::string text = flag_failure_output(flags);
                std::fwrite(text.data(), 1, text.size(), stderr);
                report_workspace_error(flags.error(), 2, "folder");
                return workspace_error_exit;
            }
            rest = flags.args();
            if (!rest.empty()) {
                positional.push_back(rest.front());
                rest.erase(rest.begin());
            }
        }
        std::string project = flags.StringValue("project");
        std::string name = flags.StringValue("name");
        const std::string base = flags.StringValue("base");
        const std::string label = flags.StringValue("label");
        const int64_t pid = flags.Int64Value("pid");
        const bool as_json = flags.BoolValue("json");
        request.argv = {"folder", "-op", op};
        if (op == "create") {
            if (project.empty() || !positional.empty()) { report_workspace_error("folder create --project P [--name N] [--base REV] [--json]", 2, "folder"); return workspace_error_exit; }
            if (name.empty()) name = project + "-" + ws::control::new_request_id().substr(0, 8);
            request.argv.insert(request.argv.end(), {"-project", project, "-id", name});
        } else if (op == "ls") {
            if (!positional.empty()) { report_workspace_error("folder ls takes no arguments", 2, "folder"); return workspace_error_exit; }
        } else {
            if (positional.size() != 1) { report_workspace_error("folder " + op + " takes one folder id", 2, "folder"); return workspace_error_exit; }
            request.argv.insert(request.argv.end(), {"-id", positional[0]});
            if (op == "lease" || op == "unlease") {
                request.argv.insert(request.argv.end(), {"-pid", std::to_string(pid)});
                if (!label.empty()) request.argv.insert(request.argv.end(), {"-label", label});
            }
        }
        if (!base.empty() && op == "rechain") {
            std::string commit = git_commit(base);
            if (commit.empty() && full_hex_object_id(base)) commit = base;
            if (commit.empty()) {
                report_workspace_error("git rev-parse --verify " + base + "^{commit}: exit status 128", 128, "folder");
                return workspace_error_exit;
            }
            request.argv.insert(request.argv.end(), {"-base", commit});
        }
        if (!base.empty() && op == "create") {
            int project_pipe[2];
            if (::pipe2(project_pipe, O_CLOEXEC) != 0) { report_workspace_error("client: capture project: pipe: " + ws::go_errno_text(errno), 1, "folder"); return workspace_error_exit; }
            ws::control::Call project_request;
            project_request.argv = {"project", "-project", project};
            project_request.quiet = true;
            project_request.stdout_fd = project_pipe[1];
            project_request.cancelled = &control_call_cancelled;
            const ws::control::Outcome project_reply = ws::control::call(project_request);
            ::close(project_pipe[1]);
            std::string text;
            char buffer[4096];
            for (ssize_t n; (n = ::read(project_pipe[0], buffer, sizeof buffer)) > 0;) text.append(buffer, static_cast<std::size_t>(n));
            ::close(project_pipe[0]);
            if (!project_reply.replied && control_call_cancelled()) {
                report_workspace_cancelled(project_reply.error.empty() ? "context canceled" : project_reply.error, 1, "folder");
                return 1;
            }
            if (!project_reply.replied || project_reply.exit_code != 0) return workspace_error_exit;
            std::string repo, ref;
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t nl = text.find('\n', at);
                const std::string_view line(text.data() + at, (nl == std::string::npos ? text.size() : nl) - at);
                if (line.starts_with("repo=")) repo = line.substr(5);
                if (line.starts_with("ref=")) ref = line.substr(4);
                if (nl == std::string::npos) break;
                at = nl + 1;
            }
            if (repo.empty() || ref.empty()) {
                report_workspace_error("client: project " + project + " did not name its repository and ref (got " + ws::go_quote(text) + ")", 1, "folder");
                return workspace_error_exit;
            }
            const std::string commit = git_commit(base);
            if (commit.empty()) {
                report_workspace_error("git rev-parse --verify " + base + "^{commit}: exit status 128", 128, "folder");
                return workspace_error_exit;
            }
            const ws::GitCaptured listed = ws::git_capture({"-c", "safe.directory=" + repo, "ls-remote", repo, ref});
            if (listed.code != 0) return workspace_error_exit;
            const std::size_t tab = listed.out.find('\t');
            const std::string published = listed.out.substr(0, tab);
            if (!full_hex_object_id(published)) {
                report_workspace_error("client: the canonical repository has no " + ref + " (ls-remote printed " + ws::go_quote(listed.out) + ")", 1, "folder");
                return workspace_error_exit;
            }
            const ws::GitCaptured fetched = ws::git_capture({"-c", "safe.directory=" + repo, "fetch", "-q", "--no-tags", "--no-write-fetch-head", repo, ref});
            if (fetched.code != 0) return workspace_error_exit;
            const ws::GitCaptured known = ws::git_capture({"cat-file", "-e", published + "^{commit}"});
            std::string revs = commit + "\n";
            if (known.code == 0) revs += "^" + published + "\n";
            const ws::GitCaptured parent = ws::git_capture({"rev-parse", "--verify", "--quiet", commit + "^"});
            const ws::GitCaptured packed = ws::git_capture({"pack-objects", "--stdout", "--revs", "--thin", "-q"}, revs);
            std::string error;
            const int objects = packed.code == 0 ? spool_bytes(packed.out, "objects", error) : -1;
            const auto modules = objects >= 0 ? ws::module_packs(".", commit, parent.code == 0 ? parent.out.substr(0, parent.out.find('\n')) : "")
                                              : std::expected<std::string, ws::IoError>(std::unexpected(ws::IoError{EINVAL, error}));
            if (!modules) error = modules.error().to_string();
            if (objects < 0 || !modules) {
                if (objects >= 0) ::close(objects);
                report_workspace_error(error, 1, "folder");
                return workspace_error_exit;
            }
            request.argv.insert(request.argv.end(), {"-base", commit, "-objects-fd", "3"});
            request.extra_fds.push_back(objects);
        }
        if (as_json) request.argv.push_back("-json");
    } else if (command == "up") {
        if (!flag_before(args, "name")) {
            const std::optional<Failure> failure = prepare_client_up(args, request);
            if (failure) {
                report_workspace_error(failure->message, failure->exit_code, "up");
                return workspace_error_exit;
            }
        } else {
            return workspace_up_name_command(args);
        }
    } else if (command == "git") {
        return workspace_git_command(request.argv);
    } else if (command == "overlay") {
        return workspace_overlay_command(request.argv);
    } else if (command == "logs") {
        return workspace_logs_command(args);
    } else if (command == "ps") {
        return workspace_ps_command(args);
    } else if (command == "down") {
        return workspace_down_command(args);
    } else if (command == "rm") {
        return workspace_rm_command(args);
    } else if (command == "agent") {
        return workspace_agent_command(args);
    } else if (command == "run-container") {
        return workspace_run_container_command(args);
    } else if (command != "cache" && command != "status" && command != "explain" && command != "config" && command != "list" && command != "head") {
        report_workspace_error("unknown workspace command " + ws::go_quote(command), 2);
        return workspace_error_exit;
    }
    rewrite_client_argv(request.argv);
    return -1;
}

} // namespace

int main(int argc, char **argv) {
    // Go's Main installs one signal.NotifyContext(SIGINT, SIGTERM) for the
    // whole program before dispatch (main.go:113-120): every route shares it.
    install_client_cancel_handler();
    ws::control::Call request;
    bool explicit_workspace_program = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--") {
            for (int j = i + 1; j < argc; ++j) {
                request.argv.emplace_back(argv[j]);
            }
            break;
        }
        if (arg == "--quiet") {
            request.quiet = true;
        } else if (arg == "--deadline-ms") {
            request.deadline = std::chrono::milliseconds(std::atoi(need(i, argc, argv, "--deadline-ms").c_str()));
        } else if (arg == "--program") {
            const std::string name = need(i, argc, argv, "--program");
            if (name == "workspace") {
                request.program = ws::control::Program::Workspace;
                explicit_workspace_program = true;
            } else if (name == "workspaced") {
                request.program = ws::control::Program::Workspaced;
            } else {
                return refuse_plain("workspace: --program is workspace or workspaced, not " + name, 2, "workspace");
            }
        } else if (arg == "--framing") {
            const std::string name = need(i, argc, argv, "--framing");
            if (name == "request") {
                request.framing = ws::control::Framing::Request;
            } else if (name == "closed") {
                request.framing = ws::control::Framing::Closed;
            } else if (name == "malformed") {
                request.framing = ws::control::Framing::Malformed;
            } else if (name == "truncated") {
                request.framing = ws::control::Framing::Truncated;
            } else if (name == "busy") {
                request.framing = ws::control::Framing::Busy;
            } else {
                return refuse_plain("workspace: unknown framing " + name, 2, "workspace");
            }
        } else if (arg == "--stdin-file") {
            request.stdin_fd = open_file(need(i, argc, argv, "--stdin-file"));
        } else if (arg == "--stdout-file") {
            request.stdout_fd = open_file(need(i, argc, argv, "--stdout-file"));
        } else if (arg == "--stderr-file") {
            request.stderr_fd = open_file(need(i, argc, argv, "--stderr-file"));
        } else if (arg == "--extra-file") {
            request.extra_fds.push_back(open_file(need(i, argc, argv, "--extra-file")));
        } else {
            return refuse_plain("workspace: unknown argument " + arg + " (request argv follows --)", 2, "workspace");
        }
    }
    if (!explicit_workspace_program) {
        rewrite_client_argv(request.argv);
    }
    if (request.program == ws::control::Program::Workspace) {
        if (request.argv.empty()) {
            std::fputs(kWorkspaceUsage.data(), stderr);
            report_workspace_error("no workspace command given", 2);
            return 2;
        }
        if (request.argv[0] == "-h" || request.argv[0] == "--help" || request.argv[0] == "help") {
            std::fputs(kWorkspaceUsage.data(), stdout);
            return 0;
        }
        if (::getuid() == 0 || ::getuid() != ::geteuid()) {
            report_workspace_error("workspace runs with the caller's own, ordinary credentials", 2);
            return 2;
        }
        if (explicit_workspace_program) {
            const int frontend_exit = workspace_frontend(request);
            if (frontend_exit >= 0) {
                return frontend_exit;
            }
        }
    }
    if (request.program == ws::control::Program::Workspace && !request.argv.empty() && request.argv[0] == "cache") {
        return workspace_cache_command(request.argv);
    }
    request.cancelled = &control_call_cancelled;
    const std::string cancel_op = request.argv.empty() ? std::string("workspace") : request.argv.front();
    const ws::control::Outcome out = ws::control::call(request);
    if (out.usage) {
        return refuse_plain(out.error, 2, cancel_op);
    }
    if (!out.replied) {
        if (command_cancel_requested()) {
            return refuse_plain(out.error.empty() ? "context canceled" : out.error, 1, cancel_op);
        }
        return refuse_plain(out.error, 1, cancel_op);
    }
    return out.exit_code;
}
