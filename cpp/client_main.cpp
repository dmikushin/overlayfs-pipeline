// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_client: the workspace program's request path. It dials
// $BUILD_SNAPSHOTTER_CONTROL (dial_control), sends one request, and exits with
// the daemon's reply exit — 75 and 128+signal included. A usage refusal from
// dial_control is exit 2 and does not connect.

#include "core/control_client.hpp"
#include "core/git_source.hpp"
#include "core/modules.hpp"
#include "core/path_util.hpp"
#include "core/workspace_cache.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "workspace: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

int open_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        std::fprintf(stderr, "workspace: open %s: %s\n", path.c_str(), std::strerror(errno));
        std::exit(1);
    }
    return fd;
}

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

void report_workspace_error(std::string message, int exit_code, std::string_view op = "workspace") {
    workspace_error_exit = exit_code;
    const std::string invocation = ws::control::new_request_id();
    std::fputs(ws::slog_text_line(message, {{"component", "workspace"}, {"op", std::string(op)},
        {"request", invocation}, {"invocation", invocation}, {"pid", std::to_string(::getpid())},
        {"exit", std::to_string(exit_code)}}).c_str(), stderr);
}

void report_cache_error(const ws::IoError &error, int exit_code = 1) {
    report_workspace_error(error.text.empty() ? error.to_string() : error.text, exit_code);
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
    const std::string dir = tmpdir == nullptr ? "/tmp" : tmpdir;
    const int fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "client: spool " + std::string(name) + " in " + dir + " (TMPDIR): open an unnamed file (O_TMPFILE): " + std::strerror(errno);
        return -1;
    }
    if (::write(fd, bytes.data(), bytes.size()) != static_cast<ssize_t>(bytes.size()) || ::lseek(fd, 0, SEEK_SET) < 0) {
        const int saved = errno;
        ::close(fd);
        error = "client: spool " + std::string(name) + " in " + dir + " (TMPDIR): " + std::strerror(saved);
        return -1;
    }
    return fd;
}

std::string folder_usage(const std::string &op) {
    return "Usage of folder " + op + ":\n"
           "  -base string\n    \tbase commit: a revision of the repository in the current directory (create, rechain)\n"
           "  -json\n    \tprint one JSON object\n"
           "  -label string\n    \tholder label (lease)\n"
           "  -name string\n    \tfolder id (create; default: a generated one)\n"
           "  -pid int\n    \tholder process (lease, unlease; default: the caller's parent) (default " + std::to_string(::getppid()) + ")\n"
           "  -project string\n    \tproject name (create)\n";
}

std::string up_usage() {
    return "Usage of up:\n"
           "  -dir string\n    \tdirectory for the project file's relative paths (default: the working directory)\n"
           "  -f string\n    \tproject file (default \"overlayfs-pipeline.yml\")\n"
           "  -source string\n    \trepository whose HEAD becomes the source of a new project, or fast-forwards an existing one\n";
}

struct ClientFlags {
    struct Flag { std::string name; char type; std::string *text; int *integer; bool *boolean; };
    std::string usage;
    std::vector<Flag> flags;
    std::vector<std::string> positional;
    std::string failure;

    ClientFlags(std::string text, std::vector<Flag> declared) : usage(std::move(text)), flags(std::move(declared)) {}

    bool parse(const std::vector<std::string> &args) {
        positional.clear();
        for (std::size_t at = 0; at < args.size();) {
            const std::string &arg = args[at];
            if (arg.size() < 2 || arg[0] != '-') { positional.assign(args.begin() + at, args.end()); return true; }
            std::size_t minuses = 1;
            if (arg[1] == '-') { minuses = 2; if (arg.size() == 2) { positional.assign(args.begin() + at + 1, args.end()); return true; } }
            std::string name = arg.substr(minuses);
            if (name.empty() || name[0] == '-' || name[0] == '=') return fail("bad flag syntax: " + arg);
            ++at;
            bool has_value = false;
            std::string value;
            if (const std::size_t equal = name.find('='); equal != std::string::npos) { value = name.substr(equal + 1); name.resize(equal); has_value = true; }
            Flag *flag = nullptr;
            for (Flag &candidate : flags) if (candidate.name == name) { flag = &candidate; break; }
            if (flag == nullptr) {
                if (name == "h" || name == "help") { std::fputs(usage.c_str(), stderr); failure = "flag: help requested"; return false; }
                return fail("flag provided but not defined: -" + name);
            }
            if (flag->type == 'b') {
                if (!has_value) value = "true";
                if (value == "1" || value == "t" || value == "T" || value == "TRUE" || value == "true" || value == "True") *flag->boolean = true;
                else if (value == "0" || value == "f" || value == "F" || value == "FALSE" || value == "false" || value == "False") *flag->boolean = false;
                else return fail("invalid boolean value " + ws::go_quote(value) + " for -" + name);
                continue;
            }
            if (!has_value) { if (at == args.size()) return fail("flag needs an argument: -" + name); value = args[at++]; }
            if (flag->type == 'i') {
                char *end = nullptr; errno = 0; const long parsed = std::strtol(value.c_str(), &end, 0);
                if (end == value.c_str() || *end != '\0' || errno == ERANGE) return fail("invalid value " + ws::go_quote(value) + " for flag -" + name + ": parse error");
                *flag->integer = static_cast<int>(parsed);
            } else *flag->text = value;
        }
        return true;
    }
private:
    bool fail(const std::string &text) { failure = text; std::fputs((text + "\n" + usage).c_str(), stderr); return false; }
};

bool workspace_frontend(ws::control::Call &request) {
    const std::string &command = request.argv.front();
    const std::vector<std::string> args = tail(request.argv);
    if (command == "service-logs") {
        request.argv.front() = "logs";
    } else if (command == "sweep") {
        if (flag_before(args, "apply")) {
            report_workspace_error("sweep -apply is the service's: it runs on the daemon's own machine "
                                   "(`workspaced sweep -config FILE -apply`); this program prints the plan", 2);
            return false;
        }
    } else if (command == "folder") {
        const std::string usage = "usage: folder create --project P [--name N] [--base REV] [--json] | folder release ID | folder ls [--json] | folder status ID | folder rechain ID [--base REV] [--json] | folder lease ID [--pid PID] [--label L] [--json] | folder unlease ID [--pid PID]";
        if (args.empty() || (args[0] != "create" && args[0] != "release" && args[0] != "ls" && args[0] != "status" && args[0] != "rechain" && args[0] != "lease" && args[0] != "unlease")) {
            report_workspace_error(usage, 2, "folder");
            return false;
        }
        const std::string op = args[0];
        std::string project, name, base, label;
        int pid = static_cast<int>(::getppid());
        bool as_json = false;
        ClientFlags flags{folder_usage(op), {{"project", 's', &project, nullptr, nullptr}, {"name", 's', &name, nullptr, nullptr}, {"base", 's', &base, nullptr, nullptr}, {"json", 'b', nullptr, nullptr, &as_json}, {"pid", 'i', nullptr, &pid, nullptr}, {"label", 's', &label, nullptr, nullptr}}};
        std::vector<std::string> rest = tail(args);
        std::vector<std::string> positional;
        while (!rest.empty()) {
            if (!flags.parse(rest)) {
                report_workspace_error(flags.failure, 2, "folder");
                return false;
            }
            rest = flags.positional;
            if (!rest.empty()) {
                positional.push_back(rest.front());
                rest.erase(rest.begin());
            }
        }
        request.argv = {"folder", "-op", op};
        if (op == "create") {
            if (project.empty() || !positional.empty()) { report_workspace_error("folder create --project P [--name N] [--base REV] [--json]", 2, "folder"); return false; }
            if (name.empty()) name = project + "-" + ws::control::new_request_id().substr(0, 8);
            request.argv.insert(request.argv.end(), {"-project", project, "-id", name});
        } else if (op == "ls") {
            if (!positional.empty()) { report_workspace_error("folder ls takes no arguments", 2, "folder"); return false; }
        } else {
            if (positional.size() != 1) { report_workspace_error("folder " + op + " takes one folder id", 2, "folder"); return false; }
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
                return false;
            }
            request.argv.insert(request.argv.end(), {"-base", commit});
        }
        if (!base.empty() && op == "create") {
            int project_pipe[2];
            if (::pipe2(project_pipe, O_CLOEXEC) != 0) { report_workspace_error("client: capture project: pipe: " + ws::go_errno_text(errno), 1, "folder"); return false; }
            ws::control::Call project_request;
            project_request.argv = {"project", "-project", project};
            project_request.quiet = true;
            project_request.stdout_fd = project_pipe[1];
            const ws::control::Outcome project_reply = ws::control::call(project_request);
            ::close(project_pipe[1]);
            std::string text;
            char buffer[4096];
            for (ssize_t n; (n = ::read(project_pipe[0], buffer, sizeof buffer)) > 0;) text.append(buffer, static_cast<std::size_t>(n));
            ::close(project_pipe[0]);
            if (!project_reply.replied || project_reply.exit_code != 0) return false;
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
                return false;
            }
            const std::string commit = git_commit(base);
            if (commit.empty()) {
                report_workspace_error("git rev-parse --verify " + base + "^{commit}: exit status 128", 128, "folder");
                return false;
            }
            const ws::GitCaptured listed = ws::git_capture({"-c", "safe.directory=" + repo, "ls-remote", repo, ref});
            if (listed.code != 0) return false;
            const std::size_t tab = listed.out.find('\t');
            const std::string published = listed.out.substr(0, tab);
            if (!full_hex_object_id(published)) {
                report_workspace_error("client: the canonical repository has no " + ref + " (ls-remote printed " + ws::go_quote(listed.out) + ")", 1, "folder");
                return false;
            }
            const ws::GitCaptured fetched = ws::git_capture({"-c", "safe.directory=" + repo, "fetch", "-q", "--no-tags", "--no-write-fetch-head", repo, ref});
            if (fetched.code != 0) return false;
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
                return false;
            }
            request.argv.insert(request.argv.end(), {"-base", commit, "-objects-fd", "3"});
            request.extra_fds.push_back(objects);
        }
        if (as_json) request.argv.push_back("-json");
    } else if (command == "up") {
        if (!flag_before(args, "name")) {
            std::string file = "overlayfs-pipeline.yml";
            std::string source, dir;
            ClientFlags flags{up_usage(), {{"f", 's', &file, nullptr, nullptr}, {"source", 's', &source, nullptr, nullptr}, {"dir", 's', &dir, nullptr, nullptr}}};
            if (!flags.parse(args)) {
                report_workspace_error(flags.failure, 2, "up");
                return false;
            }
            const auto local = [&](const std::string &path) {
                return !dir.empty() && !path.starts_with('/') ? ws::clean_path(dir + "/" + path) : path;
            };
            const int fd = ::open(local(file).c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                report_workspace_error("client: read project file: open " + local(file) + ": " + ws::go_errno_text(errno), 1, "up");
                return false;
            }
            request.argv = {"up", "-file-fd", "3"};
            request.extra_fds.push_back(fd);
            if (!source.empty()) {
                const std::string source_dir = local(source);
                const ws::GitCaptured resolved = ws::git_capture({"-C", source_dir, "rev-parse", "--verify", "HEAD^{commit}"});
                if (resolved.code != 0) {
                    ::close(fd);
                    request.extra_fds.clear();
                    std::fputs(resolved.err.c_str(), stderr);
                    report_workspace_error("git rev-parse --verify HEAD^{commit}: exit status " + std::to_string(resolved.code), resolved.code, "up");
                    return false;
                }
                const std::string tip = resolved.out.substr(0, resolved.out.find('\n'));
                const ws::GitCaptured packed = ws::git_capture({"-C", source_dir, "pack-objects", "--stdout", "--revs", "--thin", "-q"}, tip + "\n");
                std::string error;
                const int objects = packed.code == 0 ? spool_bytes(packed.out, "objects", error) : -1;
                if (packed.code != 0) error = "client: prepare objects: exit status " + std::to_string(packed.code);
                const auto packed_modules = objects >= 0 ? ws::module_packs(source_dir, tip, "")
                                                         : std::expected<std::string, ws::IoError>(std::unexpected(ws::IoError{EINVAL, error}));
                const int modules = packed_modules ? spool_bytes(*packed_modules, "modules", error) : -1;
                if (!packed_modules) error = packed_modules.error().to_string();
                if (objects < 0 || modules < 0) {
                    if (objects >= 0) ::close(objects);
                    ::close(fd);
                    request.extra_fds.clear();
                    report_workspace_error(error, 1);
                    return false;
                }
                request.argv.insert(request.argv.end(), {"-objects-fd", "4", "-modules-fd", "5", "-tip", tip});
                request.extra_fds.push_back(objects);
                request.extra_fds.push_back(modules);
            }
        } else {
            std::string file, name, bwrap;
            const std::string usage = "Usage of workspace up:\n"
                                      "  -bwrap string\n    \tthe bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release, else bwrap)\n"
                                      "  -f string\n    \tthe container file\n"
                                      "  -name string\n    \tthe container's name\n";
            ClientFlags flags{usage, {{"f", 's', &file, nullptr, nullptr}, {"name", 's', &name, nullptr, nullptr}, {"bwrap", 's', &bwrap, nullptr, nullptr}}};
            if (!flags.parse(args)) {
                report_workspace_error(flags.failure, 2);
                return false;
            }
            report_workspace_error("workspace up container route is excluded from this control-client slice", 2);
            return false;
        }
    } else if (command != "cache" && command != "status" && command != "explain" && command != "config" && command != "list" && command != "head") {
        report_workspace_error("unknown workspace command " + ws::go_quote(command), 2);
        return false;
    }
    rewrite_client_argv(request.argv);
    return true;
}

} // namespace

int main(int argc, char **argv) {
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
                std::fprintf(stderr, "workspace: --program is workspace or workspaced, not %s\n", name.c_str());
                return 2;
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
                std::fprintf(stderr, "workspace: unknown framing %s\n", name.c_str());
                return 2;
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
            std::fprintf(stderr, "workspace: unknown argument %s (request argv follows --)\n", arg.c_str());
            return 2;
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
        if (explicit_workspace_program && !workspace_frontend(request)) {
            return workspace_error_exit;
        }
    }
    if (request.program == ws::control::Program::Workspace && !request.argv.empty() && request.argv[0] == "cache") {
        return workspace_cache_command(request.argv);
    }
    const ws::control::Outcome out = ws::control::call(request);
    if (out.usage) {
        std::fprintf(stderr, "%s\n", out.error.c_str());
        return 2;
    }
    if (!out.replied) {
        std::fprintf(stderr, "%s\n", out.error.c_str());
        return 1;
    }
    return out.exit_code;
}
