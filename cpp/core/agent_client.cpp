// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of folder_agent.go agentClient and clientDelivery. The agent channel uses
// the ordinary control wire format, with an optional pack as descriptor 3.

#include "core/agent_client.hpp"

#include "core/control_client.hpp"
#include "core/git_source.hpp"
#include "core/goflag.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"

#include "sys/process.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace ws::agent {
namespace {

constexpr std::string_view kAgentEnv = "BUILD_SNAPSHOTTER_AGENT";
constexpr std::string_view kDefaultSocket = "/run/agent.sock";
constexpr std::string_view kHeadFile = "overlayfs-pipeline-folder-head";
constexpr std::string_view kUsage =
    "usage: agent sync | status | ls [-json] | explain KEY | undelete [PATH...]";

bool oid(std::string_view s) {
    // Go oidPattern (daemon.go ~53): ^([0-9a-f]{40}|[0-9a-f]{64})$.
    if (s.size() != 40 && s.size() != 64) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool request_id(std::string_view s) {
    if (s.size() != 12) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool needs_pack(const std::vector<std::string> &args) {
    return !args.empty() && (args[0] == "explain" || args[0] == "sync");
}

void write_stderr_text(std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(STDERR_FILENO, text.data(), text.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::string read_fd_all(int fd) {
    std::string out;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

std::string join_args(const std::vector<std::string> &args) {
    std::string out;
    for (const auto &a : args) {
        if (!out.empty()) out.push_back(' ');
        out += a;
    }
    return out;
}

std::string exit_status_text(int code) {
    return code < 0 ? "signal: killed" : "exit status " + std::to_string(code);
}

struct GitOutput {
    bool ok = true;
    std::string out;
    int exit_code = 1;
    std::string error;
};

// gitOutput (project.go:761): git ARGS with its stderr passed through to the
// caller's stderr always, stdout trimmed like strings.TrimSpace.
GitOutput git_output(const std::vector<std::string> &args) {
    GitOutput result;
    auto spawned = sysx::spawn_piped_session("git", args, {}, "", false);
    if (!spawned) {
        result.ok = false;
        result.exit_code = 1;
        const int err = spawned.error();
        if (err == ENOENT) {
            result.error = "git " + join_args(args) + ": exec: \"git\": executable file not found in $PATH";
        } else {
            result.error = "git " + join_args(args) + ": fork/exec git: " + go_errno_text(err);
        }
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    child.stdin_write.reset();
    std::string out;
    std::string err;
    std::thread out_reader([&] { out = read_fd_all(child.stdout_read.as_raw_fd()); });
    std::thread err_reader([&] { err = read_fd_all(child.stderr_read.as_raw_fd()); });
    out_reader.join();
    err_reader.join();
    const auto waited = ovl::sys::wait(child.pid);
    const int code = waited ? *waited : 127;
    write_stderr_text(err);
    if (code == 0) {
        result.out = trim_space(out);
        return result;
    }
    result.ok = false;
    result.exit_code = code > 0 ? code : 1;
    result.error = "git " + join_args(args) + ": " + exit_status_text(code);
    return result;
}

int temp_pack(int &open_error) {
    const std::string dir = sysx::get_env("TMPDIR").empty() ? "/tmp" : sysx::get_env("TMPDIR");
    const int fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        open_error = errno;
        return -1;
    }
    return fd;
}

std::string temp_dir() {
    const std::string configured = sysx::get_env("TMPDIR");
    return configured.empty() ? "/tmp" : configured;
}

int empty_pack(std::string &error) {
    // Go's sha1.Sum of the fixed 12-byte empty pack header.
    static constexpr std::array<unsigned char, 32> bytes = {
        'P', 'A', 'C', 'K', 0, 0, 0, 2, 0, 0, 0, 0,
        0x02, 0x9d, 0x08, 0x82, 0x3b, 0xd8, 0xa8, 0xea, 0xb5, 0x10, 0xad, 0x6a, 0xc7, 0x5c, 0x82, 0x3c, 0xfd, 0x3e, 0xd3, 0x1e};
    int open_error = 0;
    const int fd = temp_pack(open_error);
    if (fd < 0) {
        error = "agent: an unnamed temporary file in " + temp_dir() + " (O_TMPFILE): " + go_errno_text(open_error);
        return -1;
    }
    const ssize_t wrote = ::write(fd, bytes.data(), bytes.size());
    if (wrote != static_cast<ssize_t>(bytes.size()) || ::lseek(fd, 0, SEEK_SET) < 0) {
        const int err = wrote < 0 ? errno : EIO;
        ::close(fd);
        error = "agent: an unnamed temporary file in " + temp_dir() + " (O_TMPFILE): " + go_errno_text(err);
        return -1;
    }
    return fd;
}

std::vector<std::string> words(std::string_view text) {
    std::vector<std::string> out;
    std::string word;
    for (char c : std::string(text) + " ") {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            if (!word.empty()) { out.push_back(std::move(word)); word.clear(); }
        } else {
            word.push_back(c);
        }
    }
    return out;
}

// stagedBlobs (folder_agent.go:815): the index's blobs that differ from HEAD's
// tree, those the repository has. diff-index and cat-file discard stderr like
// Go's cmd.Output; ls-files goes through gitOutput and passes it through.
std::vector<std::string> staged_blobs() {
    std::vector<std::string> oids;
    const GitCaptured diff = git_capture({"diff-index", "--cached", "--no-renames", "--no-abbrev", "HEAD"});
    if (diff.code == 0) {
        for (std::size_t begin = 0; begin <= diff.out.size();) {
            const std::size_t end = diff.out.find('\n', begin);
            const std::string_view line =
                std::string_view(diff.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
            const auto fields = words(line);
            if (fields.size() >= 4 && fields[1] != "160000" && fields[3].find_first_not_of('0') != std::string::npos) {
                oids.push_back(fields[3]);
            }
            if (end == std::string::npos) break;
            begin = end + 1;
        }
    } else {
        const GitOutput listed = git_output({"ls-files", "-s"});
        if (listed.ok) {
            for (std::size_t begin = 0; begin <= listed.out.size();) {
                const std::size_t end = listed.out.find('\n', begin);
                const std::string_view line =
                    std::string_view(listed.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
                const auto fields = words(line);
                if (fields.size() >= 2 && fields[0] != "160000") oids.push_back(fields[1]);
                if (end == std::string::npos) break;
                begin = end + 1;
            }
        }
    }
    if (oids.empty()) return {};
    std::string input;
    for (const auto &id : oids) input += id + "\n";
    const GitCaptured checked = git_capture({"cat-file", "--batch-check=%(objectname) %(objecttype)"}, input);
    if (checked.code != 0) return {};
    std::vector<std::string> have;
    for (std::size_t begin = 0; begin <= checked.out.size();) {
        const std::size_t end = checked.out.find('\n', begin);
        const std::string_view line =
            std::string_view(checked.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const auto fields = words(line);
        if (fields.size() == 2 && fields[1] == "blob") have.push_back(fields[0]);
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return have;
}

struct Delivery {
    int fd = -1;
    std::vector<std::string> tips;
    int exit_code = 1;
    std::string error;
    Delivery() = default;
    Delivery(const Delivery &) = delete;
    Delivery &operator=(const Delivery &) = delete;
    Delivery(Delivery &&other) noexcept
        : fd(other.fd), tips(std::move(other.tips)), exit_code(other.exit_code), error(std::move(other.error)) {
        other.fd = -1;
    }
    Delivery &operator=(Delivery &&other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = other.fd;
            tips = std::move(other.tips);
            exit_code = other.exit_code;
            error = std::move(other.error);
            other.fd = -1;
        }
        return *this;
    }
};
static_assert(!std::is_copy_constructible_v<Delivery>);
static_assert(!std::is_copy_assignable_v<Delivery>);
static_assert(std::is_move_constructible_v<Delivery>);

// clientDelivery (folder_agent.go:759): the pack a pack-bearing request carries
// and the tips it completes, less what the folder's recorded head reaches.
Delivery pack_delivery(const std::string &gitdir, const std::vector<std::string> &args) {
    Delivery result;
    const GitOutput refs = git_output({"rev-list", "--no-walk", "--all", "--reflog"});
    if (refs.ok) result.tips = words(refs.out);
    if (result.tips.size() > 1) {
        std::vector<std::string> independent{"merge-base", "--independent"};
        independent.insert(independent.end(), result.tips.begin(), result.tips.end());
        const GitOutput merged = git_output(independent);
        if (!merged.ok) {
            result.exit_code = merged.exit_code;
            result.error = merged.error;
            return result;
        }
        result.tips = words(merged.out);
    }
    if (args.size() > 1 && args[0] == "explain" && oid(args[1]) &&
        std::find(result.tips.begin(), result.tips.end(), args[1]) == result.tips.end()) {
        result.tips.push_back(args[1]);
    }
    if (result.tips.size() > 1024) result.tips.clear();
    std::vector<std::string> revs = result.tips;
    const std::string head = gitdir + "/" + std::string(kHeadFile);
    std::ifstream heads(head);
    if (heads) {
        const std::string text((std::istreambuf_iterator<char>(heads)), {});
        const auto recorded = words(text);
        if (!recorded.empty()) {
            std::string input;
            for (const auto &word : recorded) input += word + "\n";
            const GitCaptured checked = git_capture({"cat-file", "--batch-check=%(objectname) %(objecttype)"}, input);
            if (checked.code == 0) {
                for (std::size_t begin = 0; begin <= checked.out.size();) {
                    const std::size_t end = checked.out.find('\n', begin);
                    const std::string_view line = std::string_view(checked.out).substr(
                        begin, end == std::string::npos ? std::string::npos : end - begin);
                    const auto fields = words(line);
                    if (fields.size() == 2 && fields[1] == "commit" && oid(fields[0])) revs.push_back("^" + fields[0]);
                    if (end == std::string::npos) break;
                    begin = end + 1;
                }
            }
        }
    }
    const auto staged = staged_blobs();
    revs.insert(revs.end(), staged.begin(), staged.end());
    std::string input;
    for (const auto &r : revs) input += r + "\n";

    auto spawned = sysx::spawn_piped_session("git", {"pack-objects", "--stdout", "--revs", "--local", "-q"},
                                             {}, "", false);
    if (!spawned) {
        const int err = spawned.error();
        result.exit_code = 1;
        result.error = err == ENOENT ? "exec: \"git\": executable file not found in $PATH"
                                     : "fork/exec git: " + go_errno_text(err);
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    int open_error = 0;
    const int fd = temp_pack(open_error);
    if (fd < 0) {
        // prepared closes the stream and waits for git before reporting.
        child.stdout_read.reset();
        child.stdin_write.reset();
        (void)ovl::sys::wait(child.pid);
        result.exit_code = 1;
        result.error = "client: spool objects in " + temp_dir() +
                       " (TMPDIR): open an unnamed file (O_TMPFILE): " + go_errno_text(open_error);
        return result;
    }
    std::string err;
    std::thread err_reader([&] { err = read_fd_all(child.stderr_read.as_raw_fd()); });
    const int in_fd = child.stdin_write.into_raw();
    std::thread in_writer([&] {
        std::size_t off = 0;
        while (off < input.size()) {
            const ssize_t n = ::write(in_fd, input.data() + off, input.size() - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            off += static_cast<std::size_t>(n);
        }
        ::close(in_fd);
    });
    char buf[65536];
    int copy_error = 0;
    for (;;) {
        const ssize_t n = ::read(child.stdout_read.as_raw_fd(), buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            copy_error = errno;
            break;
        }
        if (n == 0) break;
        std::size_t wrote = 0;
        while (wrote < static_cast<std::size_t>(n)) {
            const ssize_t m = ::write(fd, buf + wrote, static_cast<std::size_t>(n) - wrote);
            if (m < 0) {
                if (errno == EINTR) continue;
                copy_error = errno;
                break;
            }
            wrote += static_cast<std::size_t>(m);
        }
        if (copy_error != 0) break;
    }
    child.stdout_read.reset();
    in_writer.join();
    err_reader.join();
    write_stderr_text(err);
    const auto waited = ovl::sys::wait(child.pid);
    const int code = waited ? *waited : 127;
    if (copy_error != 0) {
        ::close(fd);
        result.exit_code = 1;
        result.error = "client: spool objects in " + temp_dir() + " (TMPDIR): " + go_errno_text(copy_error);
        return result;
    }
    if (code != 0) {
        ::close(fd);
        result.exit_code = code > 0 ? code : 1;
        result.error = "client: prepare objects: " + exit_status_text(code);
        return result;
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        const int seek_error = errno;
        ::close(fd);
        result.exit_code = 1;
        result.error = "seek " + temp_dir() + "/build-snapshotter-objects (unnamed): " + go_errno_text(seek_error);
        return result;
    }
    result.fd = fd;
    return result;
}

} // namespace

Outcome run(control::Program program, std::vector<std::string> args, bool (*cancelled)()) {
    if (args.empty()) {
        return Outcome{2, std::string(kUsage)};
    }
    if (args[0] == "explain" && args.size() > 1 && !oid(args[1]) && !request_id(args[1])) {
        const GitOutput resolved = git_output({"rev-parse", "--verify", args[1] + "^{commit}"});
        if (!resolved.ok) return Outcome{resolved.exit_code, resolved.error};
        args[1] = resolved.out;
    }
    std::string path = sysx::get_env(kAgentEnv);
    if (path.empty()) path = std::string(kDefaultSocket);
    ::setenv(std::string(control::kControlEnv).c_str(), path.c_str(), 1);
    const GitOutput gitdir = git_output({"rev-parse", "--absolute-git-dir"});
    const bool in_repo = gitdir.ok && !gitdir.out.empty();
    control::Call call;
    call.program = program;
    call.argv = args;
    call.cancelled = cancelled;
    int pack = -1;
    if (needs_pack(args)) {
        if (in_repo) {
            Delivery delivery = pack_delivery(gitdir.out, args);
            if (delivery.fd < 0) return Outcome{delivery.exit_code, delivery.error};
            pack = delivery.fd;
            call.tips = std::move(delivery.tips);
        } else {
            std::string pack_error;
            pack = empty_pack(pack_error);
            if (pack < 0) return Outcome{1, pack_error};
        }
        call.extra_fds.push_back(pack);
    }
    const control::Outcome out = control::call(call);
    if (pack >= 0) ::close(pack);
    if (out.usage) return Outcome{2, out.error};
    if (!out.replied) return Outcome{1, out.error};
    if (in_repo) {
        const std::string head_path = gitdir.out + "/" + std::string(kHeadFile);
        const int fd = ::open(head_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            std::string body;
            for (std::size_t i = 0; i < out.reply.folder_head.size(); ++i) {
                if (i != 0) body += "\n";
                body += out.reply.folder_head[i];
            }
            body += "\n";
            std::size_t off = 0;
            while (off < body.size()) {
                const ssize_t n = ::write(fd, body.data() + off, body.size() - off);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                off += static_cast<std::size_t>(n);
            }
            ::close(fd);
        }
    }
    return Outcome{out.exit_code, {}};
}

int main(int argc, char **argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    const auto fail = [](std::string_view message, int code) {
        const std::string invocation = control::new_request_id();
        std::fputs(slog_text_line(message,
                                  {{"component", "workspaced"}, {"op", "agent"},
                                   {"request", invocation}, {"invocation", invocation},
                                   {"pid", std::to_string(static_cast<long>(::getpid()))},
                                   {"exit", std::to_string(code)}})
                       .c_str(), stderr);
        return code;
    };
    goflag::FlagSet flags("agent", goflag::ErrorHandling::ContinueOnError);
    if (!flags.Parse(args)) {
        const std::string text =
            flags.help() ? flags.PrintDefaults() : flags.error() + "\n" + flags.PrintDefaults();
        std::fwrite(text.data(), 1, text.size(), stderr);
        return fail(flags.error(), 2);
    }
    const Outcome outcome = run(control::Program::Workspaced, flags.args());
    if (!outcome.error.empty()) return fail(outcome.error, outcome.exit_code);
    return outcome.exit_code;
}

} // namespace ws::agent
