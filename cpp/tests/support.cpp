// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>

#include <poll.h>
#include <sys/stat.h>

#include <cerrno>
#include <chrono>
#include <sstream>

#include <cstdio>
#include <cstring>
#include <string>

extern char **environ;

namespace ws::test {

bool set_parent_death_signal(int signal) {
    return ::prctl(PR_SET_PDEATHSIG, signal) == 0;
}

std::vector<std::string> strings_of(const std::string &path) {
    const std::string bytes = read_file(path);
    std::vector<std::string> out;
    std::string run;
    for (const char c : bytes) {
        const bool printable = c >= 0x20 && c < 0x7f;
        if (printable) {
            run.push_back(c);
        } else {
            if (run.size() >= 4) {
                out.push_back(run);
            }
            run.clear();
        }
    }
    if (run.size() >= 4) {
        out.push_back(run);
    }
    return out;
}

long proc_stat_field(pid_t pid, int number) {
    const std::string raw = read_file("/proc/" + std::to_string(pid) + "/stat");
    // comm may hold spaces and parentheses: it ends at the LAST ')'.
    const std::size_t close = raw.rfind(')');
    if (close == std::string::npos) {
        return 0;
    }
    std::istringstream fields(raw.substr(close + 1));
    std::string field;
    for (int i = 3; i <= number; ++i) {
        if (!(fields >> field)) {
            return 0;
        }
    }
    try {
        return std::stol(field);
    } catch (const std::exception &) {
        return 0;
    }
}

long proc_sid(pid_t pid) {
    if (pid <= 0) {
        return -1;
    }
    const long sid = proc_stat_field(pid, 6);
    return sid <= 0 ? -1 : sid;
}

namespace {

std::vector<char *> pointers(std::vector<std::string> &strings) {
    std::vector<char *> out;
    out.reserve(strings.size() + 1);
    for (std::string &s : strings) {
        out.push_back(s.data());
    }
    out.push_back(nullptr);
    return out;
}

} // namespace

std::string counting_script() {
    return "#!/usr/bin/env bash\n"
           "n=0 last=\n"
           "while IFS= read -r line; do n=$((n + 1)); last=$line; done\n"
           "want=0\n"
           "case $last in want=*) want=${last#want=} ;; esac\n"
           "if [ \"$n\" -eq \"$want\" ]; then exit 0; fi\n"
           "echo \"counting program: $((n)) lines, expected $want\" >&2\n"
           "exit 1\n";
}

int counting_child(const std::string &program, const std::vector<std::string> &args_from,
                   const std::vector<std::pair<std::string, std::string>> &env, const std::string &stdin_text,
                   const std::string &path, const std::string &cwd, const std::string &out_path,
                   const std::string &err_path) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    int in_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0 || ::pipe(in_pipe) != 0) {
        return -1;
    }
    const std::vector<std::string> &args = args_from;
    std::vector<std::string> argv_strings;
    argv_strings.push_back(program);
    argv_strings.insert(argv_strings.end(), args.begin(), args.end());
    // The inherited environment, then ENV and PATH: a shim script's shebang
    // is "#!/usr/bin/env bash", and env needs PATH to find bash.
    std::vector<std::string> env_strings;
    for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
        env_strings.emplace_back(*e);
    }
    for (const auto &[key, value] : env) {
        env_strings.push_back(key + "=" + value);
    }
    env_strings.push_back("PATH=" + path);
    const pid_t pid = ::fork();
    if (pid < 0) {
        for (int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], in_pipe[0], in_pipe[1]}) {
            ::close(fd);
        }
        return -1;
    }
    if (pid == 0) {
        // Both files are opened before stdin is replaced: this process's
        // stdin must not stay on one of them (a diagnosis file otherwise).
        const int out_fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const int err_fd = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        ::dup2(in_pipe[0], 0);
        ::dup2(out_fd >= 0 ? out_fd : out_pipe[1], 1);
        ::dup2(err_fd >= 0 ? err_fd : err_pipe[1], 2);
        for (int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], in_pipe[0], in_pipe[1], out_fd, err_fd}) {
            if (fd > 2) {
                ::close(fd);
            }
        }
        std::vector<char *> argv = pointers(argv_strings);
        std::vector<char *> envp = pointers(env_strings);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            ::_exit(126);
        }
        // PATH was set from the same list, so this search is the one the
        // exec would do.
        ::execvpe(program.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    ::close(in_pipe[0]);
    std::size_t off = 0;
    while (off < stdin_text.size()) {
        const ssize_t n = ::write(in_pipe[1], stdin_text.data() + off, stdin_text.size() - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(in_pipe[1]);
    // Nothing reads out_pipe or err_pipe: the child's 1 and 2 are the files
    // above, so the pipes reach EOF as soon as this process drops its ends.
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int run_counting(pid_t *pid_out, const std::string &program, const std::vector<std::string> &args,
                 const std::vector<std::pair<std::string, std::string>> &env, const std::string &stdin_text,
                 const std::string &path, const std::string &cwd, const std::string &out_path,
                 const std::string &err_path) {
    *pid_out = -1;
    const pid_t watcher = ::fork();
    if (watcher < 0) {
        return -1;
    }
    if (watcher == 0) {
        // The program, in a process of its own, so that the test can look at
        // its /proc/<pid>/stat while it runs the COUNTING shim's git.
        const int code = counting_child(program, args, env, stdin_text, path, cwd, out_path, err_path);
        ::_exit(code < 0 ? 255 : code);
    }
    int status = 0;
    while (::waitpid(watcher, &status, 0) < 0 && errno == EINTR) {
    }
    *pid_out = watcher;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string write_script(const std::string &dir, const std::string &name, const std::string &body) {
    const std::string path = dir + "/" + name;
    std::ofstream out(path, std::ios::trunc);
    out << "#!/usr/bin/env bash\n" << body << "\n";
    out.close();
    ::chmod(path.c_str(), 0755);
    return path;
}

int run_shell_script(const std::string &script, const std::vector<std::string> &args,
                     const std::vector<std::pair<std::string, std::string>> &env,
                     const std::vector<std::pair<std::string, std::string>> &replace_env, const std::string &cwd,
                     const std::string &log) {
    std::vector<std::string> env_strings;
    for (const auto &[key, value] : env) {
        env_strings.push_back(key + "=" + value);
    }
    for (const auto &[key, value] : replace_env) {
        env_strings.push_back(key + "=" + value);
    }
    std::vector<std::string> argv_strings = {"/usr/bin/env", "bash", script};
    argv_strings.insert(argv_strings.end(), args.begin(), args.end());
    const pid_t child = ::fork();
    if (child < 0) {
        return -1;
    }
    if (child == 0) {
        const int out_fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (out_fd >= 0) {
            ::dup2(out_fd, 1);
            ::close(out_fd);
        }
        // stderr goes to the caller's, so a script that dies before it opens
        // its own log says why where the runner is looking.
        std::vector<char *> argv = pointers(argv_strings);
        std::vector<char *> envp = pointers(env_strings);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            ::_exit(126);
        }
        ::execve("/usr/bin/env", argv.data(), envp.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace ws::test
