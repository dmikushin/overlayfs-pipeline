// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_pass.hpp"

#include "core/child_env.hpp"
#include "core/journal.hpp"

#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace ws {
namespace {

std::vector<std::string> current_env() {
    std::vector<std::string> values;
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) values.emplace_back(*entry);
    return values;
}

std::string errno_text(int value) { return std::string(std::strerror(value)); }

std::string signal_text(int signal) {
    std::string text = ::strsignal(signal);
    if (!text.empty()) text[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
    return "signal: " + text;
}

} // namespace

struct FolderPass::State {
    std::mutex mu;
    std::condition_variable wake;
    bool stopped = false;
    bool kicked = false;
    pid_t child = -1;
    std::thread thread;
};

FolderPass::FolderPass(std::string self, std::string config, std::string state, Log log, Sync sync)
    : self_(std::move(self)), config_(std::move(config)), state_(std::move(state)), log_(std::move(log)), sync_(std::move(sync)), state_impl_(new State) {}

FolderPass::~FolderPass() { stop(); delete state_impl_; }

void FolderPass::start() { state_impl_->thread = std::thread([this] { run(); }); }

void FolderPass::kick() {
    std::lock_guard lock(state_impl_->mu);
    state_impl_->kicked = true; // Go's buffered channel coalesces all excess kicks.
    state_impl_->wake.notify_one();
}

void FolderPass::stop() {
    if (!state_impl_) return;
    {
        std::lock_guard lock(state_impl_->mu);
        state_impl_->stopped = true;
        if (state_impl_->child > 0) (void)::kill(state_impl_->child, SIGTERM);
        state_impl_->wake.notify_one();
    }
    if (state_impl_->thread.joinable()) state_impl_->thread.join();
}

void FolderPass::abandon() {
    if (!state_impl_) return;
    {
        std::lock_guard lock(state_impl_->mu);
        state_impl_->stopped = true;
        if (state_impl_->child > 0) (void)::kill(state_impl_->child, SIGTERM);
        state_impl_->wake.notify_one();
    }
    // daemon.go cancels its context and returns without waiting for this
    // goroutine. The owner deliberately releases this object after abandon().
    if (state_impl_->thread.joinable()) state_impl_->thread.detach();
}

void FolderPass::one_pass() {
    std::error_code ec;
    if (!std::filesystem::is_directory(folder_state_dir(Layout{"", state_, "", ""}), ec)) return;
    bool records = false;
    for (const auto &entry : std::filesystem::directory_iterator(folder_state_dir(Layout{"", state_, "", ""}), ec)) {
        if (entry.path().filename().string().ends_with(".json")) { records = true; break; }
    }
    if (!records) return;
    int pipefd[2] = {-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        log_("folder pass failed; retried next period", "pipe2: " + errno_text(errno), "");
        return;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int failure = errno;
        ::close(pipefd[0]); ::close(pipefd[1]);
        log_("folder pass failed; retried next period", "fork: " + errno_text(failure), "");
        return;
    }
    if (pid == 0) {
        (void)::setsid();
        const int nullfd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nullfd >= 0) { (void)::dup2(nullfd, STDIN_FILENO); if (nullfd != STDIN_FILENO) ::close(nullfd); }
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[0]); ::close(pipefd[1]);
        std::vector<std::string> env = scrub_env(current_env());
        std::vector<char *> argv{self_.data(), const_cast<char *>("folder"), const_cast<char *>("-config"), config_.data(),
                                 const_cast<char *>("-op"), const_cast<char *>("tick"), nullptr};
        std::vector<char *> envp;
        for (std::string &value : env) envp.push_back(value.data());
        envp.push_back(nullptr);
        ::execve(argv[0], argv.data(), envp.data());
        ::dprintf(STDERR_FILENO, "fork/exec %s: %s\n", argv[0], std::strerror(errno));
        ::_exit(127);
    }
    {
        std::lock_guard lock(state_impl_->mu);
        if (state_impl_->stopped) (void)::kill(pid, SIGTERM);
        state_impl_->child = pid;
    }
    ::close(pipefd[1]);
    std::string output;
    std::array<char, 4096> buffer{};
    std::optional<std::chrono::steady_clock::time_point> cancelled;
    for (;;) {
        pollfd pfd{pipefd[0], POLLIN | POLLHUP, 0};
        const int ready = ::poll(&pfd, 1, 100);
        if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            const ssize_t got = ::read(pipefd[0], buffer.data(), buffer.size());
            if (got > 0) { output.append(buffer.data(), static_cast<size_t>(got)); continue; }
            break;
        }
        if (ready < 0 && errno != EINTR) break;
        std::lock_guard lock(state_impl_->mu);
        if (state_impl_->stopped) {
            (void)::kill(pid, SIGTERM);
            if (!cancelled) cancelled = std::chrono::steady_clock::now();
            // roundCancel sets WaitDelay to folderJobCancelBound + 10 s:
            // SIGKILL the command leader after exactly that 15-second bound.
            if (std::chrono::steady_clock::now() - *cancelled >= std::chrono::seconds(15)) (void)::kill(pid, SIGKILL);
        }
    }
    ::close(pipefd[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    {
        std::lock_guard lock(state_impl_->mu);
        if (state_impl_->child == pid) state_impl_->child = -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
        if (output.size() > 2000) output.erase(0, output.size() - 2000);
        std::string error = WIFSIGNALED(status) ? signal_text(WTERMSIG(status)) : "exit status " + std::to_string(WEXITSTATUS(status));
        log_("folder pass failed; retried next period", error, output);
    }
}

void FolderPass::run() {
    auto next_tick = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        one_pass();
        if (sync_) sync_();
        std::unique_lock lock(state_impl_->mu);
        if (state_impl_->stopped) return;
        // time.NewTicker keeps one delivery while the Go pass is running.  A
        // pass that overran its fixed-phase deadline consumes that delivery
        // now, rather than moving the next pass a full period later.
        if (next_tick <= std::chrono::steady_clock::now()) {
            do { next_tick += std::chrono::seconds(60); } while (next_tick <= std::chrono::steady_clock::now());
            continue;
        }
        state_impl_->wake.wait_until(lock, next_tick, [this] { return state_impl_->stopped || state_impl_->kicked; });
        if (state_impl_->stopped) return;
        if (state_impl_->kicked) {
            state_impl_->kicked = false;
            continue;
        }
        next_tick += std::chrono::seconds(60);
    }
}

} // namespace ws
