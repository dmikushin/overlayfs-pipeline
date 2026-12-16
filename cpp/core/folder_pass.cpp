// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_pass.hpp"

#include "core/child_env.hpp"
#include "core/journal.hpp"

#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace ws {
namespace {

std::vector<std::string> current_env() {
    std::vector<std::string> values;
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) values.emplace_back(*entry);
    return values;
}

} // namespace

struct FolderPass::State {
    std::mutex mu;
    std::condition_variable wake;
    bool stopped = false;
    bool kicked = false;
    std::thread thread;
};

FolderPass::FolderPass(std::string self, std::string config, std::string state, Log log)
    : self_(std::move(self)), config_(std::move(config)), state_(std::move(state)), log_(std::move(log)), state_impl_(new State) {}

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
        state_impl_->wake.notify_one();
    }
    if (state_impl_->thread.joinable()) state_impl_->thread.join();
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
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return;
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        std::vector<std::string> env = scrub_env(current_env());
        std::vector<char *> argv{self_.data(), const_cast<char *>("folder"), const_cast<char *>("-config"), config_.data(),
                                 const_cast<char *>("-op"), const_cast<char *>("tick"), nullptr};
        std::vector<char *> envp;
        for (std::string &value : env) envp.push_back(value.data());
        envp.push_back(nullptr);
        ::execve(argv[0], argv.data(), envp.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string output;
    std::array<char, 4096> buffer{};
    for (ssize_t read; (read = ::read(pipefd[0], buffer.data(), buffer.size())) > 0;) output.append(buffer.data(), static_cast<size_t>(read));
    ::close(pipefd[0]);
    int status = 0;
    if (pid < 0 || ::waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
        if (output.size() > 2000) output.erase(0, output.size() - 2000);
        log_("folder pass failed; retried next period", output);
    }
}

void FolderPass::run() {
    for (;;) {
        one_pass();
        std::unique_lock lock(state_impl_->mu);
        state_impl_->wake.wait_for(lock, std::chrono::seconds(60), [this] { return state_impl_->stopped || state_impl_->kicked; });
        if (state_impl_->stopped) return;
        state_impl_->kicked = false;
    }
}

} // namespace ws
